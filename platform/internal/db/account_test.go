// 文件导读：账号公开信息、配装更新影响行数检查以及并发改密安全性的单元测试。
package db

import (
	"encoding/json"
	"errors"
	"path/filepath"
	"testing"
)

// 验证账号对外 JSON 不泄露密码哈希等敏感字段；同时验证更新不存在或被触发器忽略的配装会明确返回 ErrNotFound。
func TestAccountAndAffectedRows(t *testing.T) {
	d := openTestDB(t, legacyDB(t, ""))
	got, err := d.Account(7)
	if err != nil || got != (Account{UserID: 7, Username: "甲", CreatedAt: 10}) {
		t.Fatalf("account: %+v, %v", got, err)
	}
	data, err := json.Marshal(got)
	if err != nil || string(data) != `{"user_id":7,"username":"甲","created_at":10}` {
		t.Fatalf("public account: %s, %v", data, err)
	}
	if _, err := d.Account(99); !errors.Is(err, ErrNotFound) {
		t.Errorf("missing account: %v", err)
	}
	if _, _, _, err := d.GetProfileHistory(99, 20); !errors.Is(err, ErrNotFound) {
		t.Errorf("missing profile: %v", err)
	}
	if _, err := d.PutLoadout(99, Loadout{}); !errors.Is(err, ErrNotFound) {
		t.Errorf("missing loadout: %v", err)
	}
	// 用 SQLite 触发器模拟“更新语句执行但实际影响 0 行”的边界情况，确保不会误报成功。
	if err := d.b.script("CREATE TRIGGER ignore_edit BEFORE UPDATE ON loadouts BEGIN SELECT RAISE(IGNORE); END;"); err != nil {
		t.Fatal(err)
	}
	if _, err := d.PutLoadout(7, Loadout{}); !errors.Is(err, ErrNotFound) {
		t.Errorf("ignored loadout: %v", err)
	}
}

// 验证修改密码的错误拦截、并发互斥（同一旧密码同时提交两次仅能成功一次）以及重启数据库后的持久化效果。
func TestChangePassword(t *testing.T) {
	path := filepath.Join(t.TempDir(), "password.sqlite3")
	d := openTestDB(t, path)
	const username, old = "小王 O'Neil", "原密码"
	id, loadout, err := d.Login(username, old)
	if err != nil {
		t.Fatal(err)
	}
	// 错误旧密码、空新密码或不存在的用户 ID 均须拒绝。
	for _, tc := range []struct {
		userID        int64
		before, after string
	}{{id, "错误", "新密码"}, {id, old, ""}, {id + 1, old, "新密码"}} {
		if err := d.ChangePassword(tc.userID, tc.before, tc.after); !errors.Is(err, ErrCredentials) {
			t.Fatalf("unexpected password result: %v", err)
		}
	}
	// 同一份旧密码同时发起两次改密，事务锁保证只有一次能成功，另一条返回凭据失效。
	type attempt struct {
		password string
		err      error
	}
	results := make(chan attempt, 2)
	for _, password := range []string{"新密码一", "新密码二"} {
		go func() {
			results <- attempt{password, d.ChangePassword(id, old, password)}
		}()
	}
	success, failed := <-results, <-results
	if success.err != nil {
		success, failed = failed, success
	}
	if success.err != nil || !errors.Is(failed.err, ErrCredentials) {
		t.Fatalf("concurrent changes: %v, %v", success.err, failed.err)
	}
	if err := d.Close(); err != nil {
		t.Fatal(err)
	}
	d = openTestDB(t, path)
	// 重开数据库文件后，旧密码和失败那次的新密码均不可登录，只有成功的新密码有效且配装完好保留。
	for _, password := range []string{old, failed.password} {
		if _, _, err := d.Login(username, password); !errors.Is(err, ErrCredentials) {
			t.Fatalf("obsolete password: %v", err)
		}
	}
	if gotID, got, err := d.Login(username, success.password); err != nil || gotID != id || got != loadout {
		t.Fatalf("updated login: %d, %+v, %v", gotID, got, err)
	}
}
