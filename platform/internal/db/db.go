// Package db 负责保存账号、配装和每场比赛的结果，平台重启后仍能读回这些数据。
// 在五模块架构中，db 属于模块 1（平台服务），供 HTTP 接口和匹配管理器调用。
// 首次登录时，Login 把账号写进 SQLite 并读回配装。比赛结束后，SaveReport 写入战绩。
// 玩家再通过 GetProfileHistory 查到最近几场比赛和全部比赛的总计。
package db

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"regexp"
	"sync"
	"time"
)

// 新建数据库和升级旧库共用这份列定义。数据库只拦截负数，具体有哪些武器由大厅查目录决定。
const loadoutColumns = `(
 user_id INTEGER PRIMARY KEY REFERENCES accounts(user_id),
 primary_weapon_id INTEGER NOT NULL CHECK(primary_weapon_id >= 0),
 gadget_id INTEGER NOT NULL, perk_flags INTEGER NOT NULL, updated_at INTEGER NOT NULL);`

// 这些设置只对当前连接有效。负数缓存大小以 KiB 计，-16384 即每条连接最多约 16 MiB。
// 临时排序尽量用内存。WAL 配合 NORMAL 在检查点同步磁盘，减少每份战报等待刷盘的次数。
const connectionPragmas = `
PRAGMA foreign_keys=ON;
PRAGMA synchronous=NORMAL;
PRAGMA cache_size=-16384;
PRAGMA temp_store=MEMORY;
`

// SQLite WAL 模式先把改动写进单独的日志文件，写入时其他连接通常还能读取上次提交的数据。
// 外键（REFERENCES）要求关联的记录确实存在，例如玩家统计必须指向已有的比赛和账号。
// accounts 和 loadouts 按账号一一对应。match_history 每场一行，player_match_stats 每场每人一行。
const schema = `
PRAGMA busy_timeout=5000;
PRAGMA journal_mode=WAL;
` + connectionPragmas + `
CREATE TABLE IF NOT EXISTS accounts(
 user_id INTEGER PRIMARY KEY, username TEXT NOT NULL UNIQUE,
 password_hash TEXT NOT NULL, created_at INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS loadouts` + loadoutColumns + `
CREATE TABLE IF NOT EXISTS match_history(
 match_id TEXT PRIMARY KEY, map_name TEXT NOT NULL, map_crc64 TEXT NOT NULL,
 winner_team INTEGER NOT NULL, duration_ticks INTEGER NOT NULL, finished_at INTEGER NOT NULL,
 mode_id TEXT NOT NULL DEFAULT 'conquest_standard');
CREATE TABLE IF NOT EXISTS player_match_stats(
 match_id TEXT NOT NULL REFERENCES match_history(match_id),
 user_id INTEGER NOT NULL REFERENCES accounts(user_id), slot_id INTEGER NOT NULL,
 kills INTEGER NOT NULL, deaths INTEGER NOT NULL, headshots INTEGER NOT NULL,
 captures INTEGER NOT NULL, buildings_broken INTEGER NOT NULL,
 team_id INTEGER CHECK(team_id IN (0,1)),
 PRIMARY KEY(match_id,user_id), UNIQUE(match_id,slot_id));
CREATE INDEX IF NOT EXISTS player_match_stats_user_id ON player_match_stats(user_id);
CREATE INDEX IF NOT EXISTS idx_match_history_finished_at ON match_history(finished_at DESC);
CREATE INDEX IF NOT EXISTS idx_pms_match_id_slot ON player_match_stats(match_id, slot_id);
CREATE INDEX IF NOT EXISTS idx_pms_user_kills ON player_match_stats(user_id, kills DESC);
`

// row 表示一行查询结果。用列名取值，例如 r["username"]。any 表示这里可能存着字符串、整数或空值。
type row map[string]any

// SQL 里的问号代表待填的值，args 按顺序提供这些值，玩家名字里的引号也只会被当作文字。
type statement struct {
	sql  string
	args []any
}

// update 返回实际更新的行数。两种操作系统都要在执行更新的同一条连接上取这个值。
type backend interface {
	script(string) error
	query(string, ...any) ([]row, error)
	update(string, ...any) (int64, error)
	batch([]statement) error
	close() error
}

// 同一时刻只有一个请求使用主连接 b 写入。查询可从 readers 借独立连接，读取最近提交的完整数据。
// 限制并发读的数量，防止大量刷新排行榜时耗尽内存或启动过多 Linux 子进程。
type DB struct {
	mu      sync.Mutex
	b       backend
	readers chan backend
}

var errClosed = errors.New("platform database is closed")

// 先建立当前操作系统的数据库连接，再运行建表脚本。初始化失败会关闭连接，调用方拿到的错误意味着不能开始处理请求。
func Open(path string) (*DB, error) {
	b, err := openBackend(path)
	if err != nil {
		return nil, fmt.Errorf("open SQLite database: %w", err)
	}
	if err := b.script(schema); err != nil {
		// %w 在补充出错步骤时保留原始错误。若清理也失败，errors.Join 会同时保留两个原因。
		return nil, errors.Join(fmt.Errorf("initialize platform schema: %w", err), b.close())
	}
	if err := migrateLoadouts(b); err != nil {
		// SQLite 关闭连接时会回滚尚未提交的事务，外键开关也只对本次连接生效。
		return nil, errors.Join(fmt.Errorf("migrate loadouts: %w", err), b.close())
	}
	if err := migrateReports(b); err != nil {
		return nil, errors.Join(fmt.Errorf("migrate match reports: %w", err), b.close())
	}
	d := &DB{b: b}
	// 临时库和内存库换一条连接就会变成另一个空库，所以沿用主连接。
	if path == "" || path == ":memory:" {
		return d, nil
	}
	d.readers = make(chan backend, 4)
	for range cap(d.readers) {
		reader, err := openReader(path)
		if err != nil {
			close(d.readers)
			for opened := range d.readers {
				err = errors.Join(err, opened.close())
			}
			return nil, errors.Join(fmt.Errorf("open SQLite reader: %w", err), b.close())
		}
		d.readers <- reader
	}
	return d, nil
}

// 旧库可能只缺一列，先查表结构，再把需要的修改放进同一个事务。已经升级过的库无需重写。
// 旧比赛按标准征服模式显示。旧队伍留空，查询时再按原来的槽号奇偶规则计算。
func migrateReports(b backend) error {
	var changes []statement
	for _, column := range []struct{ table, name, declaration string }{
		{"match_history", "mode_id", "TEXT NOT NULL DEFAULT 'conquest_standard'"},
		{"player_match_stats", "team_id", "INTEGER CHECK(team_id IN (0,1))"},
	} {
		rows, err := b.query("SELECT name FROM pragma_table_info(?) WHERE name=? COLLATE NOCASE", column.table, column.name)
		if err != nil {
			return err
		}
		if len(rows) == 0 {
			// 建表语句里的名字和类型都来自上面的固定列表，没有客户端输入。
			sql := "ALTER TABLE " + column.table + " ADD COLUMN " + column.name + " " + column.declaration
			changes = append(changes, statement{sql: sql})
		}
	}
	if len(changes) == 0 {
		return nil
	}
	return b.batch(changes)
}

// 旧表只允许 0 到 3。匹配时忽略大小写和空白差异，末尾的单词边界能避免把 30 也当成 3。
var legacyWeaponLimit = regexp.MustCompile(`(?i)\bBETWEEN\s+0\s+AND\s+3\b`)

func migrateLoadouts(b backend) error {
	// CREATE TABLE IF NOT EXISTS 不会更新已有表，所以要从 sqlite_master 读出当初的建表语句。
	rows, err := b.query("SELECT sql FROM sqlite_master WHERE type='table' AND name='loadouts' COLLATE NOCASE")
	if err != nil {
		return err
	}
	if len(rows) != 1 || rows[0]["sql"] == nil {
		return errors.New("missing loadouts schema")
	}
	if !legacyWeaponLimit.MatchString(rows[0]["sql"].(string)) {
		return nil
	}

	// SQLite 只能在事务外切换外键检查。把整段交给同一次调用，保证 Linux 下也始终用同一条连接。
	// 在事务里先复制每个玩家的五列数据，再替换旧表。只有最后的 COMMIT 成功，改动才会保存。
	return b.script(`
PRAGMA foreign_keys=OFF;
BEGIN IMMEDIATE;
CREATE TABLE loadouts_new` + loadoutColumns + `
INSERT INTO loadouts_new(user_id, primary_weapon_id, gadget_id, perk_flags, updated_at)
 SELECT user_id, primary_weapon_id, gadget_id, perk_flags, updated_at FROM loadouts;
DROP TABLE loadouts;
ALTER TABLE loadouts_new RENAME TO loadouts;
COMMIT;
PRAGMA foreign_keys=ON;`)
}

// 持有写锁后，逐个收回读连接。最后一条归还时不再有查询在用它们，这时才能安全关闭通道。
func (d *DB) Close() error {
	d.mu.Lock()
	// defer 会在函数退出时执行解锁，提前 return 也不会漏掉。
	defer d.mu.Unlock()
	if d.b == nil {
		return nil
	}
	var err error
	if d.readers != nil {
		for range cap(d.readers) {
			reader := <-d.readers
			err = errors.Join(err, reader.close())
		}
		close(d.readers)
	}
	err = errors.Join(err, d.b.close())
	d.b = nil
	if err != nil {
		return fmt.Errorf("close SQLite database: %w", err)
	}
	return nil
}

// 查询拿到的是数据副本，整理结果前即可归还连接。停机后从已关闭的通道读取，ok 会是 false。
func (d *DB) query(sql string, args ...any) ([]row, error) {
	if d.readers != nil {
		reader, ok := <-d.readers
		if !ok {
			return nil, errClosed
		}
		defer func() { d.readers <- reader }()
		return reader.query(sql, args...)
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.b == nil {
		return nil, errClosed
	}
	return d.b.query(sql, args...)
}

// 每个字段后面的 json 标签指定发给客户端的字段名，UpdatedAt 是平台写入的 Unix 秒数。
type Loadout struct {
	PrimaryWeaponID int64 `json:"primary_weapon_id"`
	GadgetID        int64 `json:"gadget_id"`
	PerkFlags       int64 `json:"perk_flags"`
	UpdatedAt       int64 `json:"updated_at"`
}

// 同一个人今天打两局，会有两条战绩。比赛编号区分是哪一局，账号关联到同一个人，槽号只告诉我们他在那一局占哪一格。
type PlayerStats struct {
	UserID          int64 `json:"user_id"`
	SlotID          int   `json:"slot_id"`
	Kills           int64 `json:"kills"`
	Deaths          int64 `json:"deaths"`
	Headshots       int64 `json:"headshots"`
	Captures        int64 `json:"captures"`
	BuildingsBroken int64 `json:"buildings_broken"`
	TeamID          *int  `json:"team_id,omitempty"` // 指针为空表示旧房间没填，和明确填写 0 队不同。
}

// Report 是房间交给平台的一整份战报，Players 收集本场每位真人玩家的统计数据。
type Report struct {
	MatchID       string        `json:"match_id"`
	MapName       string        `json:"map_name"`
	MapCRC64      string        `json:"map_crc64"`
	WinnerTeam    int           `json:"winner_team"`
	DurationTicks int64         `json:"duration_ticks"`
	Players       []PlayerStats `json:"player_match_stats"`
	ModeID        string        `json:"mode_id,omitempty"`
}

// CareerSummary 汇总全部对局，MatchHistoryItem 只描述其中一场。
type CareerSummary struct {
	Matches         int64 `json:"matches"`
	Wins            int64 `json:"wins"`
	Kills           int64 `json:"kills"`
	Deaths          int64 `json:"deaths"`
	Headshots       int64 `json:"headshots"`
	Captures        int64 `json:"captures"`
	BuildingsBroken int64 `json:"buildings_broken"`
}

type MatchHistoryItem struct {
	MatchID         string `json:"match_id"`
	MapName         string `json:"map_name"`
	MapCRC64        string `json:"map_crc64"`
	WinnerTeam      int64  `json:"winner_team"`
	PlayerTeam      int64  `json:"player_team"`
	Won             bool   `json:"won"`
	DurationTicks   int64  `json:"duration_ticks"`
	FinishedAt      int64  `json:"finished_at"`
	SlotID          int64  `json:"slot_id"`
	Kills           int64  `json:"kills"`
	Deaths          int64  `json:"deaths"`
	Headshots       int64  `json:"headshots"`
	Captures        int64  `json:"captures"`
	BuildingsBroken int64  `json:"buildings_broken"`
	ModeID          string `json:"mode_id,omitempty"`
}

var ErrCredentials = errors.New("invalid credentials")
var ErrNotFound = errors.New("record not found")

// 参数 n 是随机字节数，每个字节编码为两个十六进制字符。例如匹配模块请求 8 字节，会得到可在 JSON 中传送的 16 个字符。
func RandomHex(n int) (string, error) {
	if n < 0 {
		return "", errors.New("random byte count must be nonnegative")
	}
	b := make([]byte, n)
	if _, err := rand.Read(b); err != nil {
		return "", fmt.Errorf("read random bytes: %w", err)
	}
	return hex.EncodeToString(b), nil
}

// 两个平台都把 SQLite 整数读成 int64。这里用 .(int64) 从通用的列值中取出具体数字。
func loadoutFromRow(r row) Loadout {
	return Loadout{
		PrimaryWeaponID: r["primary_weapon_id"].(int64),
		GadgetID:        r["gadget_id"].(int64),
		PerkFlags:       r["perk_flags"].(int64),
		UpdatedAt:       r["updated_at"].(int64),
	}
}

// 每个账号应恰好有一份配装，查不到时返回错误，避免用全零值掩盖缺失的记录。
func (d *DB) Loadout(id int64) (Loadout, error) {
	rows, err := d.query("SELECT primary_weapon_id,gadget_id,perk_flags,updated_at FROM loadouts WHERE user_id=?", id)
	if err != nil {
		return Loadout{}, fmt.Errorf("read loadout: %w", err)
	}
	if len(rows) != 1 {
		return Loadout{}, ErrNotFound
	}
	return loadoutFromRow(rows[0]), nil
}

// 更新时间由平台写入。装备和时间一起提交，返回的值能直接作为 HTTP 响应，客户端无需自行猜测数据库保存的时间。
func (d *DB) PutLoadout(id int64, l Loadout) (Loadout, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.b == nil {
		return l, errClosed
	}
	l.UpdatedAt = time.Now().Unix()
	// 即使账号不存在，SQLite 也可能认为 UPDATE 执行成功，所以还要确认确实改到了一行。
	n, err := d.b.update("UPDATE loadouts SET primary_weapon_id=?,gadget_id=?,perk_flags=?,updated_at=? WHERE user_id=?",
		l.PrimaryWeaponID, l.GadgetID, l.PerkFlags, l.UpdatedAt, id)
	if err != nil {
		return l, fmt.Errorf("update loadout: %w", err)
	}
	if n == 0 {
		return l, ErrNotFound
	}
	return l, nil
}

// 把本场总结果和所有玩家统计放入同一事务。任一行违反主键或外键约束，整批都应回滚，避免在历史里看到半场结果。
func (d *DB) SaveReport(r Report) error {
	if r.ModeID == "" {
		r.ModeID = "conquest_standard"
	}
	// 两种旧版平局编号都保留，查询胜场时都不会和 0 队或 1 队相等。
	if r.WinnerTeam != 0 && r.WinnerTeam != 1 && r.WinnerTeam != 2 && r.WinnerTeam != 255 {
		return errors.New("invalid winner team")
	}
	// 在锁外准备好每位玩家的参数。第 0 项留给整场比赛，先插入它才能让后面的玩家统计引用这场比赛。
	stmts := make([]statement, 1+len(r.Players))
	for i, p := range r.Players {
		team := p.SlotID % 2
		if p.TeamID != nil {
			team = *p.TeamID
		}
		stmts[i+1] = statement{
			sql: `INSERT INTO player_match_stats(match_id,user_id,slot_id,kills,deaths,headshots,captures,buildings_broken,team_id)
			       VALUES(?,?,?,?,?,?,?,?,?)`,
			args: []any{r.MatchID, p.UserID, int64(p.SlotID), p.Kills, p.Deaths, p.Headshots, p.Captures, p.BuildingsBroken, int64(team)},
		}
	}
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.b == nil {
		return errClosed
	}
	stmts[0] = statement{
		sql:  "INSERT INTO match_history(match_id,map_name,map_crc64,winner_team,duration_ticks,finished_at,mode_id) VALUES(?,?,?,?,?,?,?)",
		args: []any{r.MatchID, r.MapName, r.MapCRC64, int64(r.WinnerTeam), r.DurationTicks, time.Now().Unix(), r.ModeID},
	}
	if err := d.b.batch(stmts); err != nil {
		return fmt.Errorf("save match report: %w", err)
	}
	return nil
}

// 现在小队成员可以连续占用相邻槽位，只有旧记录缺少队伍编号时才用槽号推算。
const playerTeamSQL = "COALESCE(s.team_id, s.slot_id % 2)"

// 只用统计数字做汇总，避免在处理全部历史时反复复制地图名等文本。两处胜负计算共用同一表达式。
const careerTotalsSQL = `
           COUNT(*) AS matches, COALESCE(SUM(h.winner_team = ` + playerTeamSQL + `), 0) AS wins,
           COALESCE(SUM(s.kills), 0) AS total_kills, COALESCE(SUM(s.deaths), 0) AS total_deaths,
           COALESCE(SUM(s.headshots), 0) AS total_headshots, COALESCE(SUM(s.captures), 0) AS total_captures,
           COALESCE(SUM(s.buildings_broken), 0) AS total_buildings_broken
    FROM player_match_stats s JOIN match_history h ON h.match_id = s.match_id`

func careerFromRow(r row) CareerSummary {
	return CareerSummary{
		Matches:         r["matches"].(int64),
		Wins:            r["wins"].(int64),
		Kills:           r["total_kills"].(int64),
		Deaths:          r["total_deaths"].(int64),
		Headshots:       r["total_headshots"].(int64),
		Captures:        r["total_captures"].(int64),
		BuildingsBroken: r["total_buildings_broken"].(int64),
	}
}

// 两次按玩家编号查索引。career 统计全部比赛，recent 只排序几个整数，取最近几场后才查详情。
// 同秒结束时用比赛行号倒序，保持后写入的在前。行号只在这一条查询中使用，不需要对外保存。
const profileHistorySQL = `
WITH career AS (
    SELECT ` + careerTotalsSQL + ` WHERE s.user_id = ?
), recent AS (
    SELECT s.rowid AS stat_id, h.rowid AS finish_order, h.finished_at
    FROM player_match_stats s JOIN match_history h ON h.match_id = s.match_id
    WHERE s.user_id = ?
    ORDER BY h.finished_at DESC, h.rowid DESC LIMIT ?
)
SELECT accounts.username, career.*, h.match_id, h.mode_id, h.map_name, h.map_crc64,
       h.winner_team, h.duration_ticks, recent.finished_at, s.slot_id, ` + playerTeamSQL + ` AS player_team,
       s.kills, s.deaths, s.headshots, s.captures, s.buildings_broken
FROM accounts CROSS JOIN career LEFT JOIN recent ON 1
LEFT JOIN match_history h ON h.rowid = recent.finish_order
LEFT JOIN player_match_stats s ON s.rowid = recent.stat_id
WHERE accounts.user_id = ?
ORDER BY recent.finished_at DESC, recent.finish_order DESC`

// 资料页和排行榜默认返回 20 条，每次最多取 100 条，防止一次读出整张表。
func resultLimit(limit int) int64 {
	if limit == 0 {
		return 20
	}
	return int64(min(max(limit, 1), 100))
}

// 同一条 SQL 从同一时刻的数据中读取账号名、生涯总计和最近对局，避免新战报刚好写入时总计与明细对不上。
func (d *DB) GetProfileHistory(userID int64, limit int) (string, CareerSummary, []MatchHistoryItem, error) {
	rows, err := d.query(profileHistorySQL, userID, userID, resultLimit(limit), userID)
	if err != nil {
		return "", CareerSummary{}, nil, fmt.Errorf("read profile history: %w", err)
	}
	if len(rows) == 0 {
		return "", CareerSummary{}, nil, ErrNotFound
	}
	first := rows[0]
	// 查询会把同一份生涯总计附在每一行最近对局上，因此只从首行取总计一次。
	career := careerFromRow(first)
	matches := make([]MatchHistoryItem, 0, len(rows))
	for _, r := range rows {
		// 已有账号还没打完过一场时，左连接仍返回账号和零值总计，但没有可展示的对局，保留空列表即可。
		if r["match_id"] == nil {
			continue
		}
		// 对每场最近对局单独计算是否获胜。比较的是这一场的玩家队伍和胜方，与生涯总计分开。
		playerTeam, winnerTeam := r["player_team"].(int64), r["winner_team"].(int64)
		matches = append(matches, MatchHistoryItem{
			MatchID:         r["match_id"].(string),
			ModeID:          r["mode_id"].(string),
			MapName:         r["map_name"].(string),
			MapCRC64:        r["map_crc64"].(string),
			WinnerTeam:      winnerTeam,
			PlayerTeam:      playerTeam,
			Won:             winnerTeam == playerTeam,
			DurationTicks:   r["duration_ticks"].(int64),
			FinishedAt:      r["finished_at"].(int64),
			SlotID:          r["slot_id"].(int64),
			Kills:           r["kills"].(int64),
			Deaths:          r["deaths"].(int64),
			Headshots:       r["headshots"].(int64),
			Captures:        r["captures"].(int64),
			BuildingsBroken: r["buildings_broken"].(int64),
		})
	}
	return first["username"].(string), career, matches, nil
}
