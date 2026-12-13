package db

import (
	"fmt"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// 只在测试临时库中直接生成 128 场、每场 32 人的记录。准备数据不计入查询耗时。
func statsFixture(t testing.TB) *DB {
	t.Helper()
	d := openTestDB(t, filepath.Join(t.TempDir(), "stats.sqlite3"))
	err := d.b.script(`
BEGIN;
WITH RECURSIVE players(id) AS (VALUES(1) UNION ALL SELECT id+1 FROM players WHERE id<32)
INSERT INTO accounts SELECT id, 'player-' || id, 'unused', 1 FROM players;
WITH RECURSIVE games(id) AS (VALUES(1) UNION ALL SELECT id+1 FROM games WHERE id<128)
INSERT INTO match_history SELECT 'match-' || id, 'map', '0123456789abcdef', 0, 600, id/2, 'quick' FROM games;
INSERT INTO player_match_stats
 SELECT match_id, user_id, user_id-1, user_id, 1, 1, 1, 0, (user_id-1)%2
 FROM match_history CROSS JOIN accounts;
COMMIT;`)
	if err != nil {
		t.Fatal(err)
	}
	return d
}

// 展示真实查询计划，只检查关键访问方式。不同 SQLite 版本可以选择不同的等价索引。
func TestSQLiteSettingsAndQueryPlans(t *testing.T) {
	d := statsFixture(t)
	for _, conn := range []struct {
		name  string
		query func(string, ...any) ([]row, error)
	}{
		{"writer", d.b.query},
		{"reader", d.query},
	} {
		for pragma, want := range map[string]any{
			"journal_mode": "wal", "synchronous": int64(1), "cache_size": int64(-16384),
			"temp_store": int64(2), "busy_timeout": int64(5000), "foreign_keys": int64(1),
		} {
			rows, err := conn.query("PRAGMA " + pragma)
			if err != nil || len(rows) != 1 || len(rows[0]) != 1 {
				t.Fatalf("%s %s: %v, %v", conn.name, pragma, rows, err)
			}
			for _, got := range rows[0] {
				if got != want {
					t.Fatalf("%s %s=%v, want %v", conn.name, pragma, got, want)
				}
			}
		}
	}
	rows, err := d.query(`SELECT name FROM sqlite_master WHERE type='index' AND name IN (
		'idx_match_history_finished_at', 'idx_pms_match_id_slot', 'idx_pms_user_kills')`)
	if err != nil || len(rows) != 3 {
		t.Fatalf("missing indexes: %v, %v", rows, err)
	}

	plan := func(sql string, args ...any) string {
		t.Helper()
		rows, err := d.query("EXPLAIN QUERY PLAN "+sql, args...)
		if err != nil || len(rows) == 0 {
			t.Fatalf("explain: %v", err)
		}
		var lines []string
		for _, item := range rows {
			lines = append(lines, item["detail"].(string))
		}
		details := strings.Join(lines, "\n")
		t.Log(details)
		return details
	}
	profile := plan(profileHistorySQL, int64(1), int64(1), int64(20), int64(1))
	if !strings.Contains(profile, "user_id=?") {
		t.Error("profile should use indexed player lookup")
	}
	board := plan(leaderboardQuery("total_kills"), int64(20))
	if strings.Contains(board, "TEMP B-TREE FOR GROUP BY") {
		t.Error("leaderboard should group in player index order")
	}
}

// 同时提交战报、查资料、刷榜。每份新战报给玩家 1 增加一场胜利和一次击杀。
func TestConcurrentStatsAndReports(t *testing.T) {
	d := statsFixture(t)
	const writers, readers, rounds = 2, 6, 12
	start := make(chan struct{})
	done := make(chan struct{}, writers+readers)
	for worker := range writers {
		go func() {
			defer func() { done <- struct{}{} }()
			<-start
			for i := range rounds {
				err := d.SaveReport(Report{
					MatchID: fmt.Sprintf("report-%d-%d", worker, i),
					Players: []PlayerStats{{UserID: 1, Kills: 1}},
				})
				if err != nil {
					t.Error(err)
					return
				}
			}
		}()
	}
	for worker := range readers {
		go func() {
			defer func() { done <- struct{}{} }()
			<-start
			for i := range rounds {
				if (worker+i)%2 == 0 {
					_, totals, recent, err := d.GetProfileHistory(1, 5)
					if err != nil || len(recent) != 5 || totals.Matches < 128 || totals.Matches != totals.Wins || totals.Wins != totals.Kills {
						t.Errorf("inconsistent profile: %+v, %v", totals, err)
						return
					}
					continue
				}
				board, err := d.Leaderboard("kills", 1)
				if err != nil || len(board) != 1 || board[0].UserID != 32 || board[0].Kills != 128*32 {
					t.Errorf("inconsistent ranking: %v, %v", board, err)
					return
				}
			}
		}()
	}
	close(start)
	timer := time.NewTimer(60 * time.Second)
	defer timer.Stop()
	for range writers + readers {
		select {
		case <-done:
		case <-timer.C:
			t.Fatal("concurrent statistics queries stalled")
		}
	}
	_, totals, _, err := d.GetProfileHistory(1, 1)
	if err != nil || totals.Matches != 128+writers*rounds {
		t.Fatalf("missing reports: %+v, %v", totals, err)
	}
}

// 每个并发任务模拟一个玩家反复刷新页面。用 -benchmem 同时观察每次请求的内存分配。
func BenchmarkStatsParallel(b *testing.B) {
	d := statsFixture(b)
	b.Run("Profile", func(b *testing.B) {
		b.RunParallel(func(pb *testing.PB) {
			for pb.Next() {
				if _, _, items, err := d.GetProfileHistory(1, 20); err != nil || len(items) != 20 {
					b.Errorf("profile: %d, %v", len(items), err)
					return
				}
			}
		})
	})
	b.Run("Leaderboard", func(b *testing.B) {
		b.RunParallel(func(pb *testing.PB) {
			for pb.Next() {
				if board, err := d.Leaderboard("kills", 20); err != nil || len(board) != 20 {
					b.Errorf("leaderboard: %d, %v", len(board), err)
					return
				}
			}
		})
	})
}

// 每次使用新的比赛编号，避免唯一约束冲突导致基准实际测到的只是快速失败。
func BenchmarkSaveReport(b *testing.B) {
	d := statsFixture(b)
	r := Report{Players: make([]PlayerStats, 32)}
	for i := range r.Players {
		r.Players[i] = PlayerStats{UserID: int64(i + 1), SlotID: i}
	}
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		r.MatchID = fmt.Sprintf("report-%d", i)
		if err := d.SaveReport(r); err != nil {
			b.Fatal(err)
		}
	}
}
