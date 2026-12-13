package db

import (
	"errors"
	"fmt"
)

// 排行榜和个人主页共用生涯统计字段。匿名嵌入使这些数字和排名出现在同一层 JSON 中。
type LeaderboardEntry struct {
	Rank     int     `json:"rank"`
	UserID   int64   `json:"user_id"`
	Username string  `json:"username"`
	KD       float64 `json:"kd"`
	CareerSummary
}

var ErrInvalidSort = errors.New("invalid leaderboard sort")

// 用玩家索引分组，仅为入榜的账号查昵称。没有参赛记录的账号不会占据名次。
const leaderboardSQL = `
WITH career AS (
    SELECT s.user_id, ` + careerTotalsSQL + ` GROUP BY s.user_id
    ORDER BY `

const leaderboardLimitSQL = ` DESC, s.user_id ASC LIMIT ?
)
SELECT career.*, accounts.username
FROM career JOIN accounts USING(user_id)
ORDER BY `

// 两次排序都要用相同的分数和账号编号。内层选出前几名，外层保证查出昵称后顺序仍然稳定。
func leaderboardQuery(order string) string {
	return leaderboardSQL + order + leaderboardLimitSQL + order + " DESC, career.user_id ASC"
}

func (d *DB) Leaderboard(sort string, limit int) ([]LeaderboardEntry, error) {
	// 排序字段不能用 SQL 问号占位。只拼接这里的固定表达式，不把用户输入直接放进语句。
	var order string
	switch sort {
	case "", "kills":
		order = "total_kills"
	case "wins":
		order = "wins"
	case "captures":
		order = "total_captures"
	case "headshots":
		order = "total_headshots"
	case "buildings":
		order = "total_buildings_broken"
	case "kd":
		// 乘 1.0 让 SQLite 用小数比较，零死亡时用 1 作分母，防止除零。
		order = "1.0 * total_kills / MAX(1, total_deaths)"
	default:
		return nil, ErrInvalidSort
	}
	// 分数相同按账号编号从小到大排序，重复查询时名次稳定。
	rows, err := d.query(leaderboardQuery(order), resultLimit(limit))
	if err != nil {
		return nil, fmt.Errorf("read leaderboard: %w", err)
	}
	entries := make([]LeaderboardEntry, len(rows))
	for i, r := range rows {
		career := careerFromRow(r)
		// 两个数据库后端都只需要读回整数。按排序时相同的规则计算展示用的击杀死亡比。
		entries[i] = LeaderboardEntry{
			Rank: i + 1, UserID: r["user_id"].(int64), Username: r["username"].(string),
			KD: float64(career.Kills) / float64(max(1, career.Deaths)), CareerSummary: career,
		}
	}
	return entries, nil
}

// 单场详情只公开比赛信息和玩家战绩。账号表只取昵称，不取登录凭据。
type MatchPlayer struct {
	Username string `json:"username"`
	PlayerStats
}

type MatchDetail struct {
	MatchID       string        `json:"match_id"`
	MapName       string        `json:"map_name"`
	MapCRC64      string        `json:"map_crc64"`
	ModeID        string        `json:"mode_id"`
	WinnerTeam    int           `json:"winner_team"`
	DurationTicks int64         `json:"duration_ticks"`
	FinishedAt    int64         `json:"finished_at"`
	Players       []MatchPlayer `json:"players"`
}

// 左连接让没有真人统计的旧对局也能返回基本信息。按槽号排序，不依赖房间上报玩家的先后次序。
const matchDetailSQL = `
SELECT h.map_name, h.map_crc64, h.mode_id, h.winner_team, h.duration_ticks, h.finished_at,
       a.username, s.user_id, s.slot_id, ` + playerTeamSQL + ` AS player_team,
       s.kills, s.deaths, s.headshots, s.captures, s.buildings_broken
FROM match_history h
LEFT JOIN player_match_stats s ON s.match_id = h.match_id
LEFT JOIN accounts a ON a.user_id = s.user_id
WHERE h.match_id = ? ORDER BY s.slot_id`

func (d *DB) MatchDetail(matchID string) (MatchDetail, error) {
	rows, err := d.query(matchDetailSQL, matchID)
	if err != nil {
		return MatchDetail{}, fmt.Errorf("read match detail: %w", err)
	}
	if len(rows) == 0 {
		return MatchDetail{}, ErrNotFound
	}
	first := rows[0]
	result := MatchDetail{
		MatchID: matchID, ModeID: first["mode_id"].(string),
		MapName: first["map_name"].(string), MapCRC64: first["map_crc64"].(string),
		WinnerTeam: int(first["winner_team"].(int64)), DurationTicks: first["duration_ticks"].(int64),
		FinishedAt: first["finished_at"].(int64), Players: make([]MatchPlayer, 0, len(rows)),
	}
	for _, r := range rows {
		if r["user_id"] == nil {
			continue
		}
		team := int(r["player_team"].(int64))
		username, _ := r["username"].(string)
		result.Players = append(result.Players, MatchPlayer{
			Username: username,
			PlayerStats: PlayerStats{
				UserID: r["user_id"].(int64), SlotID: int(r["slot_id"].(int64)), TeamID: &team,
				Kills: r["kills"].(int64), Deaths: r["deaths"].(int64), Headshots: r["headshots"].(int64),
				Captures: r["captures"].(int64), BuildingsBroken: r["buildings_broken"].(int64),
			},
		})
	}
	return result, nil
}
