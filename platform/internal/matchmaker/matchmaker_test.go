// 本文件测试五模块架构中模块 1 的匹配流程。
// 从玩家提交策略开始，检查队列、启动期间的等待和房间退出后的凭据处理。
// 用通道模拟进程就绪和退出，不必靠猜测真实进程的启动时间来安排请求顺序。
package matchmaker

import (
	"errors"
	"strings"
	"testing"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

func TestQueuesByMap(t *testing.T) {
	cat, err := catalog.LoadDir("../catalog/testdata")
	if err != nil {
		t.Fatal(err)
	}
	m := NewWithCatalog(nil, spawner.Config{}, 27001, 27001, cat)
	defer m.Close()
	// 两队人数和小队名完全一样，只换地图。省略地图的玩家应当加入明确选择默认图的队列。
	const second = "proving_ground"
	enqueue := func(id int64, mapID string) (Ticket, error) {
		return m.Enqueue(id, Policy{MinHumans: 3, SquadID: "friends", MapID: mapID})
	}
	if _, err := enqueue(1, "unknown_map"); !errors.Is(err, ErrInvalid) || m.Ticket(1).Status != "idle" {
		t.Fatalf("unknown map: %v", err)
	}
	for i, mapID := range []string{"", second, cat.DefaultMapID(), second} {
		ticket, err := enqueue(int64(i+1), mapID)
		if mapID == "" {
			mapID = cat.DefaultMapID()
		}
		if err != nil || ticket.Status != "queued" || ticket.MapID != mapID || ticket.QueuedPlayers != 1+i/2 {
			t.Fatalf("enqueue %d: %+v, %v", i, ticket, err)
		}
	}
	if _, err := enqueue(1, second); !errors.Is(err, ErrConflict) {
		t.Fatalf("changed map while queued: %v", err)
	}
	// 模拟端口已用完，凑齐人数的地图开房失败。另一张地图上的玩家应继续排队。
	m.ports[27001] = true
	if _, err := enqueue(5, second); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("expected port exhaustion: %v", err)
	}
	for _, id := range []int64{2, 4, 5} {
		if got := m.Ticket(id); got.Status != "failed" || got.MapID != second {
			t.Errorf("wrong failed ticket for %d: %+v", id, got)
		}
	}
	if !m.Cancel(1) || m.Ticket(3).QueuedPlayers != 1 || m.Ticket(3).MapID != cat.DefaultMapID() {
		t.Fatal("second map disturbed the default queue")
	}
}

func TestRoomUsesSelectedMap(t *testing.T) {
	m, r, _ := pendingMatch()
	r.mapID = "proving_ground"
	// 这里只核对选中的地图，假房间提供校验值就够了。
	r.room = newHeldRoom("fedcba9876543210")
	_, rooms := m.RoomSummaries()
	if len(rooms) != 1 || rooms[0].MapName != r.mapID {
		t.Fatalf("room list: %+v", rooms)
	}
	// 即使玩家名单和校验值都正确，使用平台默认图名称冒充本局地图的战报也要被拒绝。
	report := db.Report{MapName: m.cfg.MapName, MapCRC64: r.room.Info().MapCRC64, Players: []db.PlayerStats{{UserID: 1}}}
	m.mu.Lock()
	defer m.mu.Unlock()
	if err := m.validateReportLocked(r, &report); !errors.Is(err, ErrInvalid) {
		t.Fatalf("accepted wrong map name: %v", err)
	}
	report.MapName = r.mapID
	if err := m.validateReportLocked(r, &report); err != nil {
		t.Fatalf("rejected selected map: %v", err)
	}
}

func TestManualDefaultMap(t *testing.T) {
	cat, err := catalog.LoadDir("../catalog/testdata")
	if err != nil {
		t.Fatal(err)
	}
	// 手动传入的文件即使和目录里的地图同名，内容也可能不同。两种请求不能混在一间房里。
	cfg := spawner.Config{MapName: cat.DefaultMapID(), ManualDefaultMap: true, ExtraArgs: []string{"--map", "other.simmap"}}
	m := NewWithCatalog(nil, cfg, 27001, 27001, cat)
	defer m.Close()
	manual, err := m.Enqueue(1, Policy{MinHumans: 2})
	if err != nil || manual.MapID != "" || manual.QueuedPlayers != 1 {
		t.Fatalf("manual map: %+v, %v", manual, err)
	}
	listed, err := m.Enqueue(2, Policy{MinHumans: 2, MapID: cfg.MapName})
	if err != nil || listed.MapID != cfg.MapName || listed.QueuedPlayers != 1 {
		t.Fatalf("catalog map: %+v, %v", listed, err)
	}
}

func TestQueuePolicyAndPortExhaustion(t *testing.T) {
	m := New(nil, spawner.Config{}, 27001, 27001)
	defer m.Close()
	for _, p := range []Policy{
		{MinHumans: -1}, {MinHumans: 65}, {FillBots: -1}, {FillBots: 1},
		{MinHumans: 2, FillBots: 63}, {SquadID: strings.Repeat("字", 43)},
	} {
		if _, err := m.Enqueue(1, p); !errors.Is(err, ErrInvalid) {
			t.Fatalf("policy %+v: got %v, want ErrInvalid", p, err)
		}
	}

	// 省略真人数与显式填写 64 使用相同的队列。同一账号重复入队也只占一个位置。
	for _, p := range []Policy{{}, {MinHumans: 64}} {
		if ticket, err := m.Enqueue(1, p); err != nil || ticket.QueuedPlayers != 1 {
			t.Fatalf("enqueue: %+v, %v", ticket, err)
		}
	}
	p := Policy{MinHumans: 2, FillBots: 62}
	if _, err := m.Enqueue(1, p); !errors.Is(err, ErrConflict) {
		t.Fatalf("changed policy while waiting: %v", err)
	}
	if !m.Cancel(1) || m.Cancel(1) {
		t.Fatal("only the first cancellation should succeed")
	}

	// 假设唯一的端口已经被别的房间预留。最后一个人到达时开房失败，整批人都应拿到失败票。
	m.ports[27001] = true
	if _, err := m.Enqueue(1, p); err != nil {
		t.Fatal(err)
	}
	if _, err := m.Enqueue(2, p); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("port exhaustion: %v", err)
	}
	for _, id := range []int64{1, 2} {
		if got := m.Ticket(id); got.Status != "failed" || got.Error != "room startup failed" {
			t.Fatalf("user %d: %+v", id, got)
		}
	}
	if queued, rooms := m.RoomSummaries(); queued != 0 || len(rooms) != 0 {
		t.Fatalf("unexpected occupancy: %d, %+v", queued, rooms)
	}
}

// 建立已经出队、已分配端口、尚未报告就绪的一场比赛。使用固定的假凭据，方便检查兑换结果。
func pendingMatch() (*Manager, *match, *entry) {
	m := New(nil, spawner.Config{MapName: "map"}, 27001, 27001)
	r := &match{
		id: "test", secret: "secret", mapID: "map", port: 27001, started: make(chan struct{}),
		players: []spawner.Player{{UserID: 1, ConnectToken: "token"}}, redeemed: make(map[string]bool),
	}
	// 真实队列已经补齐默认人数、地图和模式，模拟中的待发票也要使用相同的完整策略。
	e := &entry{id: 1, policy: Policy{MinHumans: maxPlayers, MapID: "map", ModeID: "conquest_standard"},
		starting: r.started, ticket: Ticket{Status: "queued"}}
	m.matches[r.id], m.entries[e.id] = r, e
	m.ports[r.port], m.issued["token"] = true, true
	return m, r, e
}

func TestEarlyRoomCallbackAndPlayerRequests(t *testing.T) {
	m, r, e := pendingMatch()
	// 持锁后才发出通知，主测试随后能拿到锁就说明等待者确实让出了锁。
	waiting := make(chan struct{})
	auth := make(chan error, 1)
	go func() {
		m.mu.Lock()
		defer m.mu.Unlock()
		close(waiting)
		_, err := m.authenticateLocked(r.id, r.secret)
		auth <- err
	}()
	<-waiting
	if got, err := m.Enqueue(2, Policy{}); err != nil || got.Status != "queued" {
		t.Fatalf("unrelated player blocked: %+v, %v", got, err)
	}
	if queued, rooms := m.RoomSummaries(); queued != 1 || len(rooms) != 0 {
		t.Fatalf("unready room shown in lobby: %d, %+v", queued, rooms)
	}

	// 房间就绪前，同一玩家可能重复排队、查票或取消。它们只能看到整批更新后的状态。
	tickets := make(chan Ticket, 2)
	cancelled := make(chan bool, 1)
	go func() { tickets <- m.Ticket(1) }()
	go func() {
		ticket, err := m.Enqueue(1, Policy{})
		if err != nil {
			t.Errorf("repeat enqueue: %v", err)
		}
		tickets <- ticket
	}()
	go func() { cancelled <- m.Cancel(1) }()
	// 只准备退出通知，不启动进程。通过正式适配器检查房间就绪和退出的处理顺序。
	room := &spawner.Room{Done: make(chan struct{}), MapCRC64: "0000000000000001"}
	m.mu.Lock()
	err := m.finishLaunchLocked(r, []*entry{e}, processRoom{room}, nil)
	m.mu.Unlock()
	if err != nil {
		t.Fatal(err)
	}
	if err := <-auth; err != nil {
		t.Fatalf("early room authentication: %v", err)
	}
	for range 2 {
		if got := <-tickets; got.Status != "ready" || got.MatchID != r.id {
			t.Fatalf("unexpected ticket: %+v", got)
		}
	}
	if <-cancelled {
		t.Fatal("cancelled a player already assigned to a room")
	}
	if _, err := m.Redeem(r.id, r.secret, "token"); err != nil {
		t.Fatal(err)
	}
	if _, err := m.Redeem(r.id, r.secret, "token"); !errors.Is(err, ErrConflict) {
		t.Fatalf("redeemed the same token twice: %v", err)
	}

	// 即使退出码正常，没有合法战报也不能算作完成。正确的旧凭据和错误凭据对应不同的 HTTP 状态。
	close(room.Done)
	m.wg.Wait()
	if got := m.Ticket(1); got.Status != "failed" || got.ConnectToken != "" || len(m.matches) != 0 || m.ports[r.port] {
		t.Fatalf("incomplete cleanup: %+v", got)
	}
	report := db.Report{MatchID: r.id}
	if err := m.Report(r.secret, report); !errors.Is(err, ErrConflict) {
		t.Fatalf("late report: %v", err)
	}
	if err := m.Report("wrong", report); !errors.Is(err, ErrUnauthorized) {
		t.Fatalf("wrong credentials: %v", err)
	}
}

func TestFailedStartReleasesReservation(t *testing.T) {
	m, r, e := pendingMatch()
	cause := errors.New("fixture start failed")
	m.mu.Lock()
	err := m.finishLaunchLocked(r, []*entry{e}, nil, cause)
	m.mu.Unlock()
	if !errors.Is(err, cause) || len(m.matches) != 0 || len(m.ports) != 0 || len(m.issued) != 0 || e.starting != nil {
		t.Fatalf("failed launch did not roll back: %v", err)
	}
	select {
	case <-r.started:
	default:
		t.Fatal("startup waiters were not notified")
	}
	m.Close()
	if _, err := m.Enqueue(2, Policy{}); !errors.Is(err, ErrUnavailable) {
		t.Fatalf("accepted a new player after close: %v", err)
	}
}

// 战报行可以换序，不能重复占用同一槽位。越界、冒用他人槽位、无效统计都应在写数据库前被拒绝。
func TestReportRosterAndStats(t *testing.T) {
	m, r, _ := pendingMatch()
	r.room = newHeldRoom("000000000000000a")
	r.players = append(r.players, spawner.Player{UserID: 2, SlotID: 1})
	report := db.Report{
		MatchID: r.id, MapName: "map", MapCRC64: "0xA",
		Players: []db.PlayerStats{{UserID: 2, SlotID: 1}, {UserID: 1, SlotID: 0}},
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if err := m.validateReportLocked(r, &report); err != nil || report.MapCRC64 != r.room.Info().MapCRC64 {
		t.Fatalf("valid report: %+v, %v", report, err)
	}
	for _, p := range []db.PlayerStats{
		{UserID: 2, SlotID: 1}, {UserID: 2, SlotID: 0}, {UserID: 1, SlotID: -1},
		{UserID: 1, SlotID: 2}, {UserID: 1, Headshots: 1}, {UserID: 1, Captures: -1},
	} {
		report.Players[1] = p
		if err := m.validateReportLocked(r, &report); !errors.Is(err, ErrInvalid) {
			t.Fatalf("invalid row %+v: %v", p, err)
		}
	}
}
