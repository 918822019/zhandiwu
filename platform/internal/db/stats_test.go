package db

import (
	"errors"
	"testing"
)

// 用没有模式列和队伍列的旧表模拟升级。两名玩家在旧版分别属于 0 队和 1 队。
const oldReports = `
CREATE TABLE match_history(
 match_id TEXT PRIMARY KEY, map_name TEXT NOT NULL, map_crc64 TEXT NOT NULL,
 winner_team INTEGER NOT NULL, duration_ticks INTEGER NOT NULL, finished_at INTEGER NOT NULL);
CREATE TABLE player_match_stats(
 match_id TEXT NOT NULL REFERENCES match_history(match_id),
 user_id INTEGER NOT NULL REFERENCES accounts(user_id), slot_id INTEGER NOT NULL,
 kills INTEGER NOT NULL, deaths INTEGER NOT NULL, headshots INTEGER NOT NULL,
 captures INTEGER NOT NULL, buildings_broken INTEGER NOT NULL,
 PRIMARY KEY(match_id,user_id), UNIQUE(match_id,slot_id));
INSERT INTO match_history VALUES ('old','harbor','1234',1,600,9876);
INSERT INTO player_match_stats VALUES ('old',7,0,2,1,1,3,5),('old',19,1,4,2,0,0,0);
`

func TestReportMigration(t *testing.T) {
	// 一次完整升级，以及两种只缺一列的情况。对于已经有的列，旧值必须保留。
	for _, tc := range []struct {
		name, extraSQL, mode string
		team, wins           int64
	}{
		{"old", "", "conquest_standard", 1, 1},
		{"hasMode", "ALTER TABLE match_history ADD COLUMN mode_id TEXT NOT NULL DEFAULT 'existing';", "existing", 1, 1},
		{"hasTeam", "ALTER TABLE player_match_stats ADD COLUMN team_id INTEGER DEFAULT 0;", "conquest_standard", 0, 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			path := legacyDB(t, oldReports+tc.extraSQL)
			// 第二次打开相同的文件，确认升级只做一次。
			for range 2 {
				d := openTestDB(t, path)
				name, career, matches, err := d.GetProfileHistory(19, 0)
				if err != nil || name != "乙" || career.Wins != tc.wins || career.Kills != 4 ||
					len(matches) != 1 || matches[0].ModeID != tc.mode || matches[0].PlayerTeam != tc.team {
					t.Fatalf("profile: %q %+v %+v %v", name, career, matches, err)
				}
				result, err := d.MatchDetail("old")
				if err != nil || result.ModeID != tc.mode || result.FinishedAt != 9876 ||
					len(result.Players) != 2 || result.Players[1].TeamID == nil || int64(*result.Players[1].TeamID) != tc.team {
					t.Fatalf("old result: %+v, %v", result, err)
				}
				board, err := d.Leaderboard("kills", 1)
				if err != nil || len(board) != 1 || board[0].UserID != 19 || board[0].CareerSummary != career {
					t.Fatalf("old board: %+v, %v", board, err)
				}
				if err := d.Close(); err != nil {
					t.Fatal(err)
				}
			}
		})
	}
}

// 手动给奇数槽分配 0 队，给偶数槽分配 1 队，能发现查询仍然只按槽号推算的错误。
func TestMatchDetailAndLeaderboard(t *testing.T) {
	d := openTestDB(t, legacyDB(t, "INSERT INTO accounts VALUES (29,'丙','hash3',12),(31,'未参赛','hash4',13);"))
	if got, err := d.Leaderboard("", 0); err != nil || got == nil || len(got) != 0 {
		t.Fatalf("empty ranking: %+v, %v", got, err)
	}
	if _, err := d.MatchDetail("missing"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("missing match: %v", err)
	}
	zero, one := 0, 1
	for _, report := range []Report{
		{MatchID: "match'1", ModeID: "quick", MapName: "harbor", MapCRC64: "1234", DurationTicks: 600, WinnerTeam: 0,
			Players: []PlayerStats{
				{UserID: 7, SlotID: 1, TeamID: &zero, Kills: 8, Deaths: 2, Headshots: 3, Captures: 1},
				{UserID: 19, SlotID: 0, TeamID: &one, Kills: 8, Deaths: 3, Headshots: 4, Captures: 2, BuildingsBroken: 1},
			}},
		{MatchID: "draw-2", WinnerTeam: 2, Players: []PlayerStats{
			{UserID: 7, SlotID: 0, Kills: 2, Deaths: 2, Captures: 2},
			{UserID: 29, SlotID: 1, Kills: 2, Captures: 4, BuildingsBroken: 5},
		}},
		{MatchID: "draw-255", WinnerTeam: 255, Players: []PlayerStats{{UserID: 7, SlotID: 0}}},
	} {
		if err := d.SaveReport(report); err != nil {
			t.Fatal(err)
		}
	}
	detail, err := d.MatchDetail("match'1")
	if err != nil || detail.MatchID != "match'1" || detail.ModeID != "quick" || detail.MapName != "harbor" ||
		detail.MapCRC64 != "1234" || detail.WinnerTeam != 0 || detail.DurationTicks != 600 || detail.FinishedAt <= 0 ||
		len(detail.Players) != 2 || detail.Players[0].Username != "乙" || detail.Players[1].Username != "甲" {
		t.Fatalf("detail: %+v, %v", detail, err)
	}
	for i, player := range detail.Players {
		if player.SlotID != i || player.TeamID == nil || *player.TeamID != 1-i || player.Kills != 8 || player.Headshots != int64(4-i) {
			t.Fatalf("player %d: %+v", i, player)
		}
	}
	name, career, matches, err := d.GetProfileHistory(7, 20)
	want := CareerSummary{Matches: 3, Wins: 1, Kills: 10, Deaths: 4, Headshots: 3, Captures: 3}
	if err != nil || name != "甲" || career != want || len(matches) != 3 ||
		matches[0].WinnerTeam != 255 || matches[1].WinnerTeam != 2 || matches[0].Won || matches[1].Won ||
		!matches[2].Won || matches[2].PlayerTeam != 0 || matches[2].ModeID != "quick" {
		t.Fatalf("profile: %q, %+v, %+v, %v", name, career, matches, err)
	}
	// 两名玩家的击杀死亡比整数部分都是 2。需要比较小数部分，第三名没有死亡也要得到有效数值。
	for sort, order := range map[string][]int64{
		"": {7, 19, 29}, "kills": {7, 19, 29}, "wins": {7, 19, 29}, "captures": {29, 7, 19},
		"kd": {19, 7, 29}, "headshots": {19, 7, 29}, "buildings": {29, 19, 7},
	} {
		board, err := d.Leaderboard(sort, 0)
		if err != nil || len(board) != len(order) {
			t.Fatalf("ranking %q: %+v, %v", sort, board, err)
		}
		for i, player := range board {
			if player.Rank != i+1 || player.UserID != order[i] ||
				player.UserID == 7 && (player.Username != name || player.CareerSummary != career || player.KD != 2.5) ||
				player.UserID == 29 && player.KD != 2 {
				t.Fatalf("ranking %q: %+v", sort, board)
			}
		}
	}
	if _, err := d.Leaderboard("unknown", 20); !errors.Is(err, ErrInvalidSort) {
		t.Fatalf("invalid ranking: %v", err)
	}
}

// 战报写入失败要撤销整场数据，修正后可用同一场次编号重新提交。
func TestInvalidTeamRollback(t *testing.T) {
	d := openTestDB(t, legacyDB(t, ""))
	badTeam := 2
	report := Report{MatchID: "retry", WinnerTeam: 3}
	if err := d.SaveReport(report); err == nil {
		t.Fatal("invalid winner accepted")
	}
	report.WinnerTeam = 1
	report.Players = []PlayerStats{{UserID: 7, SlotID: 0, TeamID: &badTeam}}
	if err := d.SaveReport(report); err == nil {
		t.Fatal("invalid team accepted")
	}
	report.Players = nil
	if err := d.SaveReport(report); err != nil {
		t.Fatal(err)
	}
	detail, err := d.MatchDetail(report.MatchID)
	if err != nil || detail.ModeID != "conquest_standard" || detail.Players == nil || len(detail.Players) != 0 {
		t.Fatalf("match without players: %+v, %v", detail, err)
	}
}
