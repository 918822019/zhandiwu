// Package matchmaker 负责排队、分房、验票和核对战报。
// 它位于五模块架构的模块 1（平台服务），连接 HTTP 接口、数据库和负责启动房间的 spawner。
// 玩家入队 → 人数凑齐 → 预留端口并启动房间 → 发放入场票 → 房间上报成绩 → 进程退出，回收端口。
package matchmaker

import (
	"cmp"
	"crypto/subtle"
	"errors"
	"fmt"
	"slices"
	"sort"
	"sync"
	"time"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/formatutil"
	"platform_srv/internal/spawner"
)

// 这四种错误供 HTTP 层用 errors.Is 分辨，即使外层添加了排错信息，也能返回原来的状态码。
var (
	ErrInvalid      = errors.New("invalid matchmaking request")
	ErrUnauthorized = errors.New("invalid room credentials")
	ErrConflict     = errors.New("room state conflict")
	ErrUnavailable  = errors.New("room startup failed")
)

const (
	maxPlayers = 64
	// 只保留最近的结算凭据和终态票，正在排队或比赛的玩家不参与淘汰。
	maxEnded     = 1024
	maxCompleted = 4096
)

// 策略记录玩家实际选择的条件。不同地图、模式或人数要求会分开等人。
type Policy struct {
	MinHumans int    `json:"min_human_players"`
	FillBots  int    `json:"fill_bots"`
	SquadID   string `json:"squad_id,omitempty"`
	MapID     string `json:"map_id,omitempty"`
	ModeID    string `json:"mode_id,omitempty"`
}

// 匹配票表示一个账号当前的排队或开房结果。ready 时能读取房间 UDP 地址、分配给该玩家的槽位、入场令牌和地图校验值。
type Ticket struct {
	Status         string `json:"status"`
	MatchID        string `json:"match_id,omitempty"`
	ServerIP       string `json:"server_ip,omitempty"`
	ServerPort     int    `json:"server_port,omitempty"`
	ConnectToken   string `json:"connect_token,omitempty"`
	SlotID         int    `json:"slot_id"`
	AssignedWeapon int64  `json:"assigned_weapon"`
	MapID          string `json:"map_id,omitempty"`
	MapCRC64       string `json:"map_crc64,omitempty"`
	ProcessID      int    `json:"process_id,omitempty"`
	NUMANode       int    `json:"numa_node"`
	QueuedPlayers  int    `json:"queued_players,omitempty"`
	Error          string `json:"error,omitempty"`
	ModeID         string `json:"mode_id,omitempty"`
	TeamID         int    `json:"team_id"`
	SquadID        int    `json:"squad_id"`
	GadgetID       int64  `json:"gadget_id"`
	PerkFlags      int64  `json:"perk_flags"`
	MaxPlayers     int    `json:"max_players,omitempty"`
	StartedAt      int64  `json:"started_at,omitempty"`
}

type entry struct {
	id       int64
	policy   Policy
	queue    Policy // 派对可和散人一起凑齐人数，原始策略里的邀请码只用于分队。
	ticket   Ticket
	starting <-chan struct{} // 同一批玩家共用一条通知通道，nil 表示不用再等房间启动。
}

// 大厅只展示房间概况，不能把玩家的入场令牌或房间的结算凭据也发出去。
type RoomSummary struct {
	MatchID    string `json:"match_id"`
	Port       int    `json:"port"`
	Humans     int    `json:"humans"`
	Bots       int    `json:"bots"`
	MapName    string `json:"map_name"`
	ServerIP   string `json:"server_ip"`
	ModeID     string `json:"mode_id,omitempty"`
	MapCRC64   string `json:"map_crc64"`
	MaxPlayers int    `json:"max_players"`
	StartedAt  int64  `json:"started_at"`
	Status     string `json:"status"`
}

type match struct {
	id, secret string
	mapID      string // 开房时确定本局地图，列出房间和核对战报时都查这里。
	mode       catalog.ModeEntry
	startedAt  int64
	port       int
	bots       int
	players    []spawner.Player
	redeemed   map[string]bool
	started    chan struct{} // 启动成功或失败都会关闭。关闭之后，room 就不会再变了。
	room       RoomHandle
	saving     chan struct{} // 只在这局写战报时有值。关闭后，同一局的重试和退出回收才能继续。
	reported   bool
}

// Stats 只记录人数、房间数和整局的成败，不包含任何账号或令牌。
// 前两项是当前值。其余三项从大厅启动时累加，房间退出或历史票据被淘汰都不会清零。
type Stats struct {
	QueuedPlayers   int
	ActiveRooms     int
	MatchesStarted  uint64
	MatchesFinished uint64
	MatchesFailed   uint64
}

// HTTP 请求和后台收尾任务可能同时改表。sync.Mutex 是互斥锁，一次只让一个任务改动这些共享数据。
// 名字带 Locked 的方法由调用者先加锁，方法返回时仍持有锁。启动进程和等待它退出时会让出锁。
type Manager struct {
	mu                         sync.Mutex
	store                      Store
	launcher                   RoomLauncher
	catalog                    *catalog.Catalog // 大厅展示清单和匹配时校验配装共用这份目录。
	rules                      mapRules
	cfg                        spawner.Config
	portMin, portMax, nextPort int
	entries                    map[int64]*entry
	queues                     map[Policy][]*entry
	matches                    map[string]*match
	ended                      map[string]string
	ports                      map[int]bool
	issued                     map[string]bool
	endedOrder                 []string
	completed                  []*entry
	parties                    map[string]*Party
	membership                 map[int64]*Party
	stats                      Stats
	closed                     bool
	wg                         sync.WaitGroup
}

// NewWithDeps 让调用方提供存档和开房方式。旧脚本指定过默认地图时，仍沿用原来的地图名。
func NewWithDeps(store Store, launcher RoomLauncher, c spawner.Config, first, last int, cat *catalog.Catalog) *Manager {
	if cat == nil {
		cat = catalog.Default()
	}
	if c.MapName == "" {
		c.MapName = cat.DefaultMapID()
	}
	return &Manager{
		store: store, launcher: launcher, catalog: cat, rules: cat, cfg: c,
		portMin: first, portMax: last, nextPort: first,
		entries: make(map[int64]*entry), queues: make(map[Policy][]*entry),
		matches: make(map[string]*match), ended: make(map[string]string),
		ports: make(map[int]bool), issued: make(map[string]bool),
		parties: make(map[string]*Party), membership: make(map[int64]*Party),
	}
}

// 让 HTTP 接口和开房流程读取同一份目录，避免大厅允许选择房间不认识的装备。
func (m *Manager) Catalog() *catalog.Catalog { return m.catalog }

// Stats 在改票用的同一把锁里复制五个数。即使有很多队列，查询指标也无需遍历队列或排序房间。
func (m *Manager) Stats() Stats {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.stats
}

// UDP 端口池是分给各个房间的一段号码。轮流尝试每个号码，先查平台是否已预留，再问系统是否空闲。
// 真正绑定端口的是房间进程，启动失败或进程退出时才能把号码还给端口池。
func (m *Manager) allocPortLocked() (int, error) {
	if m.portMin < 1 || m.portMax > 65535 || m.portMin > m.portMax {
		return 0, errors.New("invalid UDP port range")
	}
	for i := 0; i <= m.portMax-m.portMin; i++ {
		p := m.nextPort
		m.nextPort++
		if m.nextPort > m.portMax {
			m.nextPort = m.portMin
		}
		if !m.ports[p] && m.launcher.FreePort(p) {
			m.ports[p] = true
			return p, nil
		}
	}
	return 0, errors.New("no free UDP port")
}

// 为每位玩家生成一次性入场令牌。正在启动和运行的各个房间之间也不能重号。
func (m *Manager) tokenLocked() (string, error) {
	for {
		t, err := db.RandomHex(8)
		if err != nil {
			return "", fmt.Errorf("generate connection token: %w", err)
		}
		if t != "0000000000000000" && !m.issued[t] {
			m.issued[t] = true
			return t, nil
		}
	}
}

// 房间刚启动时，同一账号的查票、取消和重复入队都要等这一批的结果。
// 等待前放开锁，否则启动任务拿不到锁，就无法写回结果。重新加锁后再查表，避免使用旧记录。
func (m *Manager) entryLocked(id int64) *entry {
	for {
		e := m.entries[id]
		if e == nil || e.starting == nil {
			return e
		}
		done := e.starting
		m.mu.Unlock()
		<-done
		m.mu.Lock()
	}
}

// 同一玩家重复提交相同请求时可取回原票。达到真人数门槛后，最后入队的请求负责启动房间。
func (m *Manager) Enqueue(id int64, p Policy) (Ticket, error) {
	// 玩家提交的地图必须在清单里。旧脚本手动指定文件时保留空编号，让该队列沿用原配置。
	// 其余情况先补齐默认地图，让旧客户端和明确选择默认图的新客户端能排在一起。
	if p.MapID != "" && !m.rules.HasMap(p.MapID) {
		return Ticket{}, ErrInvalid
	}
	if p.MapID == "" && !m.cfg.ManualDefaultMap {
		p.MapID = m.cfg.MapName
	}
	// 先补全地图的默认模式，再比较排队策略。显式选择默认模式与省略它的效果相同。
	mode, ok := m.resolveMode(p.MapID, p.ModeID)
	if !ok {
		return Ticket{}, ErrInvalid
	}
	p.ModeID = mode.ID
	if p.MinHumans == 0 {
		p.MinHumans = maxPlayers
	}
	// 先检查真人数，再用剩余名额限制机器人数量。len 对字符串计算 UTF-8 字节数。
	if p.MinHumans < 1 || p.MinHumans > maxPlayers || p.FillBots < 0 || p.FillBots > maxPlayers-p.MinHumans || len(p.SquadID) > 128 {
		return Ticket{}, ErrInvalid
	}
	m.mu.Lock()
	// defer 把解锁安排在函数返回时执行，下面无论走哪条返回路径都不会忘记解锁。
	defer m.mu.Unlock()
	e := m.entryLocked(id)
	if m.closed {
		return Ticket{}, ErrUnavailable
	}
	// 旧版手填的小队名隔离私人队列。正式派对则保留邀请码分队，同时允许其他玩家补齐人数。
	queue := p
	party := m.membership[id]
	if party != nil {
		if p.SquadID != "" && p.SquadID != party.PartyID || len(party.Members) > mode.SquadSize {
			return Ticket{}, ErrConflict
		}
		p.SquadID = party.PartyID
		queue.SquadID = ""
	}
	if e != nil {
		switch e.ticket.Status {
		case "queued", "ready", "reported":
			if e.policy != p {
				return Ticket{}, ErrConflict
			}
			return m.ticketLocked(e), nil
		}
	}
	if party != nil {
		// 已经在等人的队友选定了本次策略，避免同一派对分散到不同模式或地图里。
		for _, member := range party.Members {
			if other := m.entries[member]; other != nil && other.ticket.Status == "queued" && other.policy != p {
				return Ticket{}, ErrConflict
			}
		}
		party.ModeID, party.SquadSize = mode.ID, mode.SquadSize
	}
	e = &entry{id: id, policy: p, queue: queue, ticket: Ticket{Status: "queued", MapID: p.MapID, ModeID: p.ModeID, NUMANode: -1}}
	m.entries[id] = e
	batch := append(m.queues[queue], e)
	m.stats.QueuedPlayers++
	if len(batch) < p.MinHumans {
		m.queues[queue] = batch
		return m.ticketLocked(e), nil
	}
	// 每次只加一人，人数一到就整批出队。后来的同策略玩家会排进新队列，不能改动本批名单。
	delete(m.queues, queue)
	m.stats.QueuedPlayers -= len(batch)
	if err := m.launchLocked(batch, p.FillBots); err != nil {
		return e.ticket, fmt.Errorf("%w: %w", ErrUnavailable, err)
	}
	return e.ticket, nil
}

// Cancel 只允许仍在等待的玩家取消排队。持有和入队相同的锁，保证一名玩家不会同时被移出队列又进入新房间的名单。
func (m *Manager) Cancel(userID int64) bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.cancelLocked(m.entryLocked(userID))
}

func (m *Manager) cancelLocked(e *entry) bool {
	if e == nil || e.ticket.Status != "queued" {
		return false
	}
	queue := m.queues[e.queue]
	i := slices.Index(queue, e)
	if i < 0 {
		return false
	}
	// 只删这个账号所在策略队列中的一个位置，其他人的先后顺序保持不变；最后再清掉按账号查票用的索引。
	queue = slices.Delete(queue, i, i+1)
	m.stats.QueuedPlayers--
	if len(queue) == 0 {
		delete(m.queues, e.queue)
	} else {
		m.queues[e.queue] = queue
	}
	delete(m.entries, e.id)
	return true
}

// Leave 只放弃本人的票。原房间仍能提交整场战报，但还没有兑换的旧令牌立即失效。
func (m *Manager) Leave(userID int64) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	e := m.entryLocked(userID)
	if e == nil {
		return nil
	}
	if e.ticket.Status == "queued" {
		return ErrConflict
	}
	if r := m.matches[e.ticket.MatchID]; r != nil && e.ticket.ConnectToken != "" {
		r.redeemed[e.ticket.ConnectToken] = true
	}
	delete(m.entries, userID)
	return nil
}

// 同一个人可能已经换了新票。淘汰旧记录时比较指针，不能仅凭账号删除当前票。
func (m *Manager) rememberLocked(e *entry) {
	if len(m.completed) >= maxCompleted {
		old := m.completed[0]
		m.completed[0] = nil
		m.completed = m.completed[1:]
		if m.entries[old.id] == old {
			delete(m.entries, old.id)
		}
	}
	m.completed = append(m.completed, e)
}

// Rooms 供 HTTP 接口查询大厅。沿用 RoomSummaries，让新旧调用方看到相同的排序和人数。
func (m *Manager) Rooms() (int, []RoomSummary) { return m.RoomSummaries() }

// RoomSummaries 在同一把锁内统计排队人数和已就绪的房间。刚出队但还未就绪的房间不能加入，暂不显示。
func (m *Manager) RoomSummaries() (queued int, rooms []RoomSummary) {
	m.mu.Lock()
	queued = m.stats.QueuedPlayers
	rooms = make([]RoomSummary, 0, len(m.matches))
	for _, r := range m.matches {
		if r.room != nil {
			rooms = append(rooms, m.summaryLocked(r))
		}
	}
	m.mu.Unlock()
	// 下面只操作已复制好的列表，不再读共享表，排序期间别人也能查票。
	// Go 的 map 没有固定遍历顺序，按端口排序让同一批房间在大厅多次刷新时保持稳定顺序。
	sort.Slice(rooms, func(i, j int) bool { return rooms[i].Port < rooms[j].Port })
	return queued, rooms
}

// 列表和详情共用一个转换函数，只公开房间信息，隐藏每位玩家的票据。
func (m *Manager) summaryLocked(r *match) RoomSummary {
	status := "ready"
	if r.reported {
		status = "reported"
	}
	return RoomSummary{
		MatchID: r.id, Port: r.port, Humans: len(r.players), Bots: r.bots,
		MapName: cmp.Or(r.mapID, m.cfg.MapName), ServerIP: m.cfg.ServerIP,
		ModeID: r.mode.ID, MapCRC64: r.room.Info().MapCRC64, MaxPlayers: maxPlayers,
		StartedAt: r.startedAt, Status: status,
	}
}

func (m *Manager) Room(id string) (RoomSummary, bool) {
	m.mu.Lock()
	defer m.mu.Unlock()
	r := m.matches[id]
	if r == nil || r.room == nil {
		return RoomSummary{}, false
	}
	return m.summaryLocked(r), true
}

// 先复制已存的票，只有仍在排队时才填入队列此刻的人数。返回值按查询时刻计算，不必每有一人加入就改写之前的所有票。
func (m *Manager) ticketLocked(e *entry) Ticket {
	t := e.ticket
	if t.Status == "queued" {
		t.QueuedPlayers = len(m.queues[e.queue])
	}
	return t
}

// 没有登记过的账号得到 idle。已登记的账号在锁内读取票据，避免房间刚好退出时拿到一半旧、一半新的状态。
func (m *Manager) Ticket(id int64) Ticket {
	m.mu.Lock()
	defer m.mu.Unlock()
	if e := m.entryLocked(id); e != nil {
		return m.ticketLocked(e)
	}
	return Ticket{Status: "idle", NUMANode: -1}
}

// 先为一场比赛准备独立的房号、结算凭据和端口。平台预留号码后，其他开房请求就不能再选它。
func (m *Manager) reserveLocked(entries []*entry, bots int) (*match, error) {
	matchID, err := db.RandomHex(16)
	if err != nil {
		return nil, fmt.Errorf("generate match ID: %w", err)
	}
	secret, err := db.RandomHex(32)
	if err != nil {
		return nil, fmt.Errorf("generate report token: %w", err)
	}
	port, err := m.allocPortLocked()
	if err != nil {
		return nil, err
	}
	r := &match{
		id: matchID, secret: secret, port: port, bots: bots, started: make(chan struct{}),
		mapID:   entries[0].policy.MapID,
		players: make([]spawner.Player, len(entries)), redeemed: make(map[string]bool),
	}
	r.mode, _ = m.rules.Mode(entries[0].policy.ModeID)
	for i, e := range entries {
		token, err := m.tokenLocked()
		if err != nil {
			m.undoReservationLocked(r)
			return nil, err
		}
		// 入房名单在这里固定下来。i 是本局的槽号，user_id 是数据库账号；后面收到战报，还要用这份名单把两者对回去。
		r.players[i] = spawner.Player{UserID: e.id, SlotID: i, ConnectToken: token}
	}
	assignSquads(entries, r.players, r.mode.SquadSize)
	return r, nil
}

// 开房失败或进程退出后，端口和这局的令牌都不必继续占用内存。旧房号无法再通过验票。
func (m *Manager) undoReservationLocked(r *match) {
	delete(m.ports, r.port)
	for _, p := range r.players {
		delete(m.issued, p.ConnectToken)
	}
}

// 配装查询和等待进程就绪可能很慢，整个步骤都在匹配锁外执行。此时只有启动任务可读写这份名单。
func (m *Manager) startRoom(r *match) (RoomHandle, error) {
	for i, p := range r.players {
		loadout, err := m.store.Loadout(p.UserID)
		if err != nil {
			return nil, fmt.Errorf("load user %d loadout: %w", p.UserID, err)
		}
		// 换回旧目录后，存档里可能还有第 5 把武器。本局临时用编号 0，不改玩家保存的配装。
		if m.catalog.HasWeapon(loadout.PrimaryWeaponID) {
			r.players[i].AssignedWeapon = loadout.PrimaryWeaponID
		}
		if m.catalog.HasGadget(loadout.GadgetID) {
			r.players[i].GadgetID = loadout.GadgetID
		}
		if m.catalog.ValidPerkFlags(loadout.PerkFlags) {
			r.players[i].PerkFlags = loadout.PerkFlags
		}
	}
	// 在锁外检查旧地图文件是否存在，其他地图排队时就不用等磁盘读取。
	path, crc := m.rules.MapAsset(r.mapID, m.cfg.ForceMapV2)
	return m.launcher.Start(m.cfg, spawner.Request{
		MatchID: r.id, ReportToken: r.secret, Port: r.port, Bots: r.bots, Players: r.players,
		MapName: r.mapID, MapCRC64: crc, MapPath: path, WeaponsPath: m.catalog.WeaponsPath(),
		ModeID: r.mode.ID, Mode: r.mode,
	})
}

// 进程刚打印就绪信息就可能回调平台验票。先登记房号，再放开锁启动，回调就能找到正在启动的这一局。
func (m *Manager) launchLocked(entries []*entry, bots int) (err error) {
	// 预留端口和启动进程都有可能失败。无论哪一步出错，整批只计一次失败，每人都能重新入队。
	ready := false
	defer func() {
		if !ready {
			m.stats.MatchesFailed++
			for _, e := range entries {
				e.ticket = Ticket{Status: "failed", MapID: e.policy.MapID, ModeID: e.policy.ModeID, NUMANode: -1, Error: ErrUnavailable.Error()}
				m.rememberLocked(e)
			}
		}
	}()
	r, err := m.reserveLocked(entries, bots)
	if err != nil {
		return err
	}
	m.matches[r.id] = r
	for _, e := range entries {
		e.starting = r.started
	}
	// 后登记的 defer 先执行。即使查配装或启动时发生 panic，也要先拿回锁、归还端口并唤醒查票者。
	// 否则 HTTP 层即便能恢复这次请求，其他玩家也会一直等不到结果。
	var room RoomHandle
	m.mu.Unlock()
	defer func() {
		m.mu.Lock()
		err = m.finishLaunchLocked(r, entries, room, err)
		ready = err == nil
	}()
	room, err = m.startRoom(r)
	return err
}

// 启动失败就撤回登记，成功才填入每位玩家的专属票据并安排后台收尾。
func (m *Manager) finishLaunchLocked(r *match, entries []*entry, room RoomHandle, err error) error {
	// close 关闭通道就像一次通知所有等待者。无论成败，等它们拿到锁时，整批票据都已更新。
	defer close(r.started)
	for _, e := range entries {
		e.starting = nil
	}
	if room == nil && err == nil {
		err = errors.New("launcher returned no room")
	}
	if err != nil {
		delete(m.matches, r.id)
		m.undoReservationLocked(r)
		return fmt.Errorf("start match %s on UDP port %d: %w", r.id, r.port, err)
	}
	r.room = room
	r.startedAt = time.Now().Unix()
	info := room.Info()
	m.stats.ActiveRooms++
	m.stats.MatchesStarted++
	for i, e := range entries {
		p := r.players[i]
		e.ticket = Ticket{Status: "ready", MatchID: r.id, ServerIP: m.cfg.ServerIP, ServerPort: r.port,
			ConnectToken: p.ConnectToken, SlotID: p.SlotID, AssignedWeapon: p.AssignedWeapon,
			TeamID: p.TeamID, SquadID: p.SquadID, GadgetID: p.GadgetID, PerkFlags: p.PerkFlags,
			ModeID: r.mode.ID, StartedAt: r.startedAt, MaxPlayers: maxPlayers,
			MapID: r.mapID, MapCRC64: info.MapCRC64, ProcessID: info.PID, NUMANode: info.Node}
	}
	// goroutine 是 Go 的轻量并发任务。让它在后台等房间退出，当前请求就能马上把入场票发给玩家。
	m.wg.Add(1)
	go m.reap(r)
	return nil
}

// 先在锁外等子进程退出，再进入锁内收回端口。finished 要同时满足正常退出和已提交战报，只有退出码为零仍可能被判定为 failed。
func (m *Manager) reap(r *match) {
	defer m.wg.Done()
	err := r.room.Wait()
	m.mu.Lock()
	defer m.mu.Unlock()
	m.waitReportLocked(r)
	// 按房间而非按玩家计数。即使所有人都已离房，结果也只取决于战报和进程退出状态。
	finished := err == nil && r.reported
	m.stats.ActiveRooms--
	if finished {
		m.stats.MatchesFinished++
	} else {
		m.stats.MatchesFailed++
	}
	// 退出后只保留房号和结算凭据，足以区分旧房间重试与错误凭据。进程对象和整份名单可以释放。
	delete(m.matches, r.id)
	if len(m.endedOrder) >= maxEnded {
		delete(m.ended, m.endedOrder[0])
		m.endedOrder = m.endedOrder[1:]
	}
	m.ended[r.id] = r.secret
	m.endedOrder = append(m.endedOrder, r.id)
	m.undoReservationLocked(r)
	for _, p := range r.players {
		e := m.entries[p.UserID]
		// 后台收尾针对的是 r 这场比赛。先核对玩家当前票上的比赛编号，避免用上一场的退出结果改写另一张票。
		if e == nil || e.ticket.MatchID != r.id {
			continue
		}
		if finished {
			e.ticket.Status = "finished"
		} else {
			e.ticket.Status = "failed"
			if err != nil {
				e.ticket.Error = "room exited unsuccessfully"
			} else {
				e.ticket.Error = "room exited without report"
			}
		}
		// 房间已退出，旧票再也不能用来入场。
		e.ticket.ConnectToken = ""
		m.rememberLocked(e)
	}
}

// 先核对房号与该房间独有的结算凭据，再拒绝已退出或已上报的房间。redeem 和 report 共用这两个前置条件。
func (m *Manager) authenticateLocked(id, secret string) (*match, error) {
	r := m.matches[id]
	if r == nil {
		if old, ok := m.ended[id]; ok && subtle.ConstantTimeCompare([]byte(old), []byte(secret)) == 1 {
			return nil, ErrConflict
		}
		return nil, ErrUnauthorized
	}
	if subtle.ConstantTimeCompare([]byte(r.secret), []byte(secret)) != 1 {
		return nil, ErrUnauthorized
	}
	if r.room == nil {
		// 只等这个房间。启动失败时 room 仍是 nil，和从未登记成功的房间一样不能验票。
		m.mu.Unlock()
		<-r.started
		m.mu.Lock()
		if r.room == nil {
			return nil, ErrUnauthorized
		}
	}
	m.waitReportLocked(r)
	if m.matches[id] != r || r.reported {
		return nil, ErrConflict
	}
	return r, nil
}

// Redeem 只替房间验票，不转发 UDP 游戏数据。查名单和标记令牌已使用放在同一把锁下，避免两次兑换同时成功。
func (m *Manager) Redeem(id, secret, token string) (spawner.Player, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	r, err := m.authenticateLocked(id, secret)
	if err != nil {
		return spawner.Player{}, err
	}
	if r.redeemed[token] {
		return spawner.Player{}, ErrConflict
	}
	for _, p := range r.players {
		if subtle.ConstantTimeCompare([]byte(token), []byte(p.ConnectToken)) == 1 {
			r.redeemed[token] = true
			return p, nil
		}
	}
	return spawner.Player{}, ErrUnauthorized
}

// 战报可以打乱行顺序，但地图、每位真人和他的槽位都必须与建房时一致。校验通过后统一保存规格化的地图校验值。
func (m *Manager) validateReportLocked(r *match, report *db.Report) error {
	crc, err := formatutil.NormalizeCRC(report.MapCRC64)
	if err != nil || crc != r.room.Info().MapCRC64 || report.MapName != cmp.Or(r.mapID, m.cfg.MapName) ||
		(report.ModeID != "" && report.ModeID != r.mode.ID) ||
		(report.WinnerTeam != 0 && report.WinnerTeam != 1 && report.WinnerTeam != 2 && report.WinnerTeam != 255) ||
		report.DurationTicks < 0 || len(report.Players) != len(r.players) || len(report.Players) > maxPlayers {
		return ErrInvalid
	}
	report.MapCRC64 = crc
	report.ModeID = r.mode.ID
	// 先确认人数，再复制名单。即使错误请求带来很长的数组，也不用为它再分配一整份内存。
	// 队号放在一个连续数组里，最多再申请一次内存，不必为每名玩家分别申请。
	report.Players = slices.Clone(report.Players)
	teams := make([]int, len(r.players))
	var seen [maxPlayers]bool
	for i, p := range report.Players {
		// 先检查下标范围，再按槽位查名单，避免错误的槽号导致数组越界。一个槽位只能计一次成绩。
		if p.SlotID < 0 || p.SlotID >= len(r.players) || seen[p.SlotID] || r.players[p.SlotID].UserID != p.UserID {
			return ErrInvalid
		}
		if p.Kills < 0 || p.Deaths < 0 || p.Headshots < 0 || p.Headshots > p.Kills || p.Captures < 0 || p.BuildingsBroken < 0 {
			return ErrInvalid
		}
		// 老房间可能不带队号。用开局时的名单补齐，避免同队好友被按槽位奇偶算到对面。
		team := r.players[p.SlotID].TeamID
		if p.TeamID != nil && *p.TeamID != team {
			return ErrInvalid
		}
		teams[i] = team
		report.Players[i].TeamID = &teams[i]
		seen[p.SlotID] = true
	}
	return nil
}

// 写战报时，只让同一局的验票、重复上报和退出回收等待。失败后允许下一次上报重试，
// 所以重新拿到锁时，还要检查是否已经有另一份重试开始写入。
func (m *Manager) waitReportLocked(r *match) {
	for r.saving != nil {
		done := r.saving
		m.mu.Unlock()
		<-done
		m.mu.Lock()
	}
}

// 先在锁内登记这局正在保存，再放开锁等数据库。其他房间和大厅查票不用跟着等磁盘。
func (m *Manager) saveReportLocked(r *match, report db.Report) error {
	r.saving = make(chan struct{})
	m.mu.Unlock()
	defer func() {
		m.mu.Lock()
		close(r.saving)
		r.saving = nil
	}()
	return m.store.SaveReport(report)
}

// Report 在锁内核对战报，写入成功后才更新票据。等待者要等到这里解锁才能看到最终结果。
func (m *Manager) Report(secret string, report db.Report) error {
	m.mu.Lock()
	defer m.mu.Unlock()
	r, err := m.authenticateLocked(report.MatchID, secret)
	if err != nil {
		return err
	}
	if err := m.validateReportLocked(r, &report); err != nil {
		return err
	}
	if err := m.saveReportLocked(r, report); err != nil {
		return fmt.Errorf("save report for match %s: %w", r.id, err)
	}
	// 此时数据库已接受战报，进程可能还没有退出，因此票先变成 reported。等 reap 读到正常退出结果后，票才会变成 finished。
	r.reported = true
	for _, p := range r.players {
		if e := m.entries[p.UserID]; e != nil && e.ticket.MatchID == r.id {
			e.ticket.Status = "reported"
		}
	}
	return nil
}

// 优雅停机先禁止开新房，再取出仍在启动或运行的房间。放开锁后，启动和收尾任务才能继续写回状态。
func (m *Manager) Close() {
	m.mu.Lock()
	m.closed = true
	rooms := make([]*match, 0, len(m.matches))
	for _, r := range m.matches {
		rooms = append(rooms, r)
	}
	m.mu.Unlock()
	for _, r := range rooms {
		// 已经启动的房间会立即通过。等到通知时，成功启动的进程都已在 WaitGroup 中登记。
		<-r.started
		if r.room != nil {
			r.room.Kill()
		}
	}
	// WaitGroup 记录还有几个后台任务没结束。每个 reap 退出时调用 Done，全部完成才允许上层关闭数据库。
	m.wg.Wait()
}
