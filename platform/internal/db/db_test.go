// 本文件为模块 1（平台服务）中的数据库代码编写自动测试，运行 go test 时执行。
// 测试会在临时目录里创建真正的 SQLite 文件，模拟玩家登录、保存配装、房间上报和玩家查询。
// 重新打开文件可以验证数据确实写到了磁盘，故意提交错误战报可以验证失败时不会留下半份记录。
package db

import (
	"errors"
	"path/filepath"
	"sync"
	"testing"
)

// t.Helper 让测试失败时显示调用这段代码的位置。t.Cleanup 确保测试即使提前失败也会先关库再清理临时目录。
func openTestDB(t testing.TB, path string) *DB {
	t.Helper()
	d, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if err := d.Close(); err != nil {
			t.Error(err)
		}
	})
	return d
}

// 直接用旧版建表语句准备两个玩家，绕开会自动升级的 Open。所有数据只写到测试的临时目录。
func legacyDB(t *testing.T, extraSQL string) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "legacy.sqlite3")
	b, err := openBackend(path)
	if err != nil {
		t.Fatal(err)
	}
	defer func() {
		if err := b.close(); err != nil {
			t.Error(err)
		}
	}()
	err = b.script(`
CREATE TABLE accounts(
 user_id INTEGER PRIMARY KEY, username TEXT NOT NULL UNIQUE,
 password_hash TEXT NOT NULL, created_at INTEGER NOT NULL);
CREATE TABLE loadouts(
 user_id INTEGER PRIMARY KEY REFERENCES accounts(user_id),
 primary_weapon_id INTEGER NOT NULL CHECK(primary_weapon_id BETWEEN 0 AND 3),
 gadget_id INTEGER NOT NULL, perk_flags INTEGER NOT NULL, updated_at INTEGER NOT NULL);
INSERT INTO accounts VALUES (7,'甲','hash1',10),(19,'乙','hash2',11);
INSERT INTO loadouts VALUES (7,3,9,42,12345),(19,0,2,8,67890);
` + extraSQL)
	if err != nil {
		t.Fatal(err)
	}
	return path
}

func TestMigrateLoadouts(t *testing.T) {
	path := legacyDB(t, "")
	d := openTestDB(t, path)
	want := map[int64]Loadout{
		7:  {PrimaryWeaponID: 3, GadgetID: 9, PerkFlags: 42, UpdatedAt: 12345},
		19: {PrimaryWeaponID: 0, GadgetID: 2, PerkFlags: 8, UpdatedAt: 67890},
	}
	// 逐人核对配装和原始时间，防止升级时给玩家互换配装或重置更新时间。
	check := func() {
		t.Helper()
		for id, expected := range want {
			if got, err := d.Loadout(id); err != nil || got != expected {
				t.Fatalf("loadout %d: got %+v, want %+v, err %v", id, got, expected, err)
			}
		}
	}
	check()
	// 取消旧上限后，负数和没有账号的配装仍然不能写入。
	if _, err := d.PutLoadout(7, Loadout{PrimaryWeaponID: -1}); err == nil {
		t.Fatal("negative weapon ID accepted")
	}
	if err := d.b.script("INSERT INTO loadouts VALUES (99,0,0,0,0)"); err == nil {
		t.Fatal("foreign key check disabled after migration")
	}
	saved, err := d.PutLoadout(7, Loadout{PrimaryWeaponID: 4, GadgetID: 5, PerkFlags: 6})
	if err != nil {
		t.Fatal(err)
	}
	want[7] = Loadout{PrimaryWeaponID: 4, GadgetID: 5, PerkFlags: 6, UpdatedAt: saved.UpdatedAt}
	// 再次启动应能读回第 5 把武器，另一名玩家的旧配装也应保持不变。
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	d = openTestDB(t, path)
	check()
}

func TestMigrateLoadoutsRollback(t *testing.T) {
	// 模拟老库中有一条损坏的记录。第二行复制失败时，第一行和原表也必须原封不动地保留。
	path := legacyDB(t, `
PRAGMA ignore_check_constraints=ON;
UPDATE loadouts SET primary_weapon_id=-1 WHERE user_id=19;
PRAGMA ignore_check_constraints=OFF;`)
	if d, err := Open(path); err == nil {
		d.Close()
		t.Fatal("migration unexpectedly accepted corrupt data")
	}
	b, err := openBackend(path)
	if err != nil {
		t.Fatal(err)
	}
	defer b.close()
	rows, err := b.query("SELECT user_id, primary_weapon_id FROM loadouts ORDER BY user_id")
	if err != nil || len(rows) != 2 || rows[0]["user_id"] != int64(7) || rows[0]["primary_weapon_id"] != int64(3) ||
		rows[1]["user_id"] != int64(19) || rows[1]["primary_weapon_id"] != int64(-1) {
		t.Fatalf("legacy records changed: %v %v", rows, err)
	}
	if rows, err := b.query("SELECT name FROM sqlite_master WHERE name='loadouts_new'"); err != nil || len(rows) != 0 {
		t.Fatalf("leftover migration table: %v %v", rows, err)
	}
}

func TestPersistenceAndAtomicReport(t *testing.T) {
	path := filepath.Join(t.TempDir(), "platform.sqlite3")
	d := openTestDB(t, path)
	// goroutine 是 Go 的轻量级并发任务。WaitGroup 像计数器，每个任务开始前加一，结束时减一，全部完成才继续。
	var wg sync.WaitGroup
	// 通道能暂存所有返回的账号编号，任务不用等主流程接收就能结束。相同用户名应始终得到同一个编号。
	const attempts = 8
	ids := make(chan int64, attempts)
	for range attempts {
		wg.Add(1)
		go func() {
			defer wg.Done() // 不论登录成功还是提前返回，都告诉 WaitGroup 这个任务结束了。
			id, _, err := d.Login("并发 O'Neil", "a-password")
			if err != nil {
				t.Error(err)
				return
			}
			ids <- id
		}()
	}
	wg.Wait()
	close(ids)
	if len(ids) != attempts {
		t.Fatalf("got %d successful logins, want %d", len(ids), attempts)
	}
	var id int64
	for n := range ids {
		if id == 0 {
			id = n
		}
		if n != id {
			t.Fatalf("duplicate account: %d vs %d", id, n)
		}
	}
	// 同名登录不应重置原密码。errors.Is 即使在错误外面加了步骤说明，也能认出最初的错误。
	if _, _, err := d.Login("并发 O'Neil", "incorrect"); !errors.Is(err, ErrCredentials) {
		t.Fatalf("wrong password: %v", err)
	}
	want := Loadout{PrimaryWeaponID: 3, GadgetID: 9, PerkFlags: 42}
	if _, err := d.PutLoadout(id, want); err != nil {
		t.Fatal(err)
	}
	// 模拟服务重启。第二次登录时应读回刚才保存的配装，不能被建号用的默认值覆盖。
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	d = openTestDB(t, path)
	gotID, l, err := d.Login("并发 O'Neil", "a-password")
	if err != nil || gotID != id || l.PrimaryWeaponID != 3 || l.GadgetID != 9 || l.PerkFlags != 42 {
		t.Fatalf("lost data: %d %+v %v", gotID, l, err)
	}
	// 同一场比赛里一个账号出现两次，第二行统计会触发唯一性约束。整场比赛连同第一行统计也必须撤销。
	r := Report{MatchID: "match-test", MapName: "map", MapCRC64: "0123456789abcdef", WinnerTeam: 1, DurationTicks: 60,
		Players: []PlayerStats{{UserID: id, SlotID: 0}, {UserID: id, SlotID: 1}}}
	if err = d.SaveReport(r); err == nil {
		t.Fatal("duplicate stats unexpectedly accepted")
	}
	rows, err := d.query("SELECT count(*) AS n FROM match_history")
	if err != nil || len(rows) != 1 || rows[0]["n"] != int64(0) {
		t.Fatalf("partial transaction: %v %v", rows, err)
	}
	// 修正后同一比赛编号可以成功写入一次。再次提交同一份数据应被拒绝，避免给玩家重复计分。
	r.Players = r.Players[:1]
	if err = d.SaveReport(r); err != nil {
		t.Fatal(err)
	}
	if err = d.SaveReport(r); err == nil {
		t.Fatal("duplicate report unexpectedly accepted")
	}
}

// 查询条数只限制明细。即使只看最近一场，生涯总计也要包含更早的比赛。
func TestProfileHistory(t *testing.T) {
	d := openTestDB(t, filepath.Join(t.TempDir(), "history.sqlite3"))
	id, _, err := d.Login("新玩家", "a-password")
	if err != nil {
		t.Fatal(err)
	}
	// 空切片会编码成 JSON 的 []，nil 会编码成 null。客户端需要的是可直接遍历的列表。
	name, totals, matches, err := d.GetProfileHistory(id, 0)
	if err != nil || name != "新玩家" || totals != (CareerSummary{}) || matches == nil || len(matches) != 0 {
		t.Fatalf("empty profile: %q %+v %#v %v", name, totals, matches, err)
	}
	// 第一场在 0 队取胜，第二场换到 1 队失利，顺便检验胜场和总击杀数的计算。
	for i, matchID := range []string{"first", "second"} {
		r := Report{
			MatchID: matchID, MapName: "map", MapCRC64: "0123456789abcdef", WinnerTeam: 0, DurationTicks: 60,
			Players: []PlayerStats{{UserID: id, SlotID: i, Kills: int64(i + 1)}},
		}
		if err := d.SaveReport(r); err != nil {
			t.Fatal(err)
		}
	}
	_, totals, matches, err = d.GetProfileHistory(id, 1)
	want := CareerSummary{Matches: 2, Wins: 1, Kills: 3}
	if err != nil || totals != want || len(matches) != 1 || matches[0].MatchID != "second" || matches[0].Won {
		t.Fatalf("latest profile: %+v %+v %v", totals, matches, err)
	}
}

// 模拟服务停机时仍有请求抵达。重复关闭应当安全，所有后续操作都应报告数据库已关闭。
func TestClosedDatabase(t *testing.T) {
	d := openTestDB(t, filepath.Join(t.TempDir(), "closed.sqlite3"))
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	if _, _, err := d.Login("late", "password"); !errors.Is(err, errClosed) {
		t.Errorf("Login after close: %v", err)
	}
	if _, err := d.Loadout(1); !errors.Is(err, errClosed) {
		t.Errorf("Loadout after close: %v", err)
	}
	if _, err := d.PutLoadout(1, Loadout{}); !errors.Is(err, errClosed) {
		t.Errorf("PutLoadout after close: %v", err)
	}
	if err := d.SaveReport(Report{}); !errors.Is(err, errClosed) {
		t.Errorf("SaveReport after close: %v", err)
	}
	if _, _, _, err := d.GetProfileHistory(1, 1); !errors.Is(err, errClosed) {
		t.Errorf("GetProfileHistory after close: %v", err)
	}
}

// 同一列先后返回中文、空串和 NULL。读到最后一行后，第一行的文字仍应完整保留。
func TestQueryTextRows(t *testing.T) {
	d := openTestDB(t, filepath.Join(t.TempDir(), "text.sqlite3"))
	const name = "玩家 O'Neil"
	rows, err := d.query("SELECT ? AS 昵称 UNION ALL SELECT ? UNION ALL SELECT NULL", name, "")
	if err != nil {
		t.Fatal(err)
	}
	if len(rows) != 3 || rows[0]["昵称"] != name || rows[1]["昵称"] != "" || rows[2]["昵称"] != nil {
		t.Fatalf("unexpected text rows: %#v", rows)
	}
}

// 两种操作系统都要拒绝缺少参数的查询。失败后再执行一次正确查询，确认连接仍能使用。
func TestMissingQueryParameter(t *testing.T) {
	d := openTestDB(t, filepath.Join(t.TempDir(), "parameters.sqlite3"))
	if _, err := d.query("SELECT ? AS n"); err == nil {
		t.Fatal("missing SQLite parameter unexpectedly accepted")
	}
	rows, err := d.query("SELECT ? AS n", int64(42))
	if err != nil || len(rows) != 1 || rows[0]["n"] != int64(42) {
		t.Fatalf("query after parameter error: %v %v", rows, err)
	}
}
