package matchmaker

import (
	"errors"
	"sync"
	"testing"

	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

// 三个队列中，第一、二个只差模式，第二、三个只差地图。任意两个队列都不能互相补人。
func TestInjectedQueuesAndCrashRecovery(t *testing.T) {
	launcher := &memoryLauncher{}
	m := NewWithDeps(&memoryStore{}, launcher, spawner.Config{}, 27100, 27100, nil)
	defer m.Close()
	m.rules = memoryMaps{"port": {}, "range": {}}
	policies := []Policy{
		{MinHumans: 2, MapID: "port", ModeID: "conquest_standard"},
		{MinHumans: 2, MapID: "port", ModeID: "duo"},
		{MinHumans: 2, MapID: "range", ModeID: "duo"},
	}
	for i, p := range policies {
		for range 2 {
			// 相同账号重复入队应返回原票，不占新位置。
			got, err := m.Enqueue(int64(i+1), p)
			if err != nil || got.Status != "queued" || got.QueuedPlayers != 1 {
				t.Fatalf("queue %d: %+v, %v", i, got, err)
			}
		}
	}
	if got := m.Stats(); got != (Stats{QueuedPlayers: 3}) {
		t.Fatalf("before launch: %+v", got)
	}
	ready, err := m.Enqueue(4, policies[1])
	if err != nil || ready.Status != "ready" || m.Ticket(2).MatchID != ready.MatchID {
		t.Fatalf("selected wrong queue: %+v, %v", ready, err)
	}
	if !m.Cancel(3) || m.Cancel(3) || m.Ticket(1).Status != "queued" {
		t.Fatal("cancel affected another queue")
	}
	if got := m.Stats(); got != (Stats{QueuedPlayers: 1, ActiveRooms: 1, MatchesStarted: 1}) {
		t.Fatalf("after launch: %+v", got)
	}

	// 模拟非零退出码。即使一名玩家已经离开，另一名玩家也应得到失败票，旧凭据全部失效。
	old := launcher.request
	if err := m.Leave(4); err != nil {
		t.Fatal(err)
	}
	launcher.room.exitErr = errors.New("simulated room crash")
	launcher.room.Kill()
	m.wg.Wait()
	failed := m.Ticket(2)
	if failed.Status != "failed" || failed.ConnectToken != "" || failed.Error != "room exited unsuccessfully" ||
		m.Ticket(4).Status != "idle" || len(m.ports)+len(m.issued)+len(m.matches) != 0 {
		t.Fatalf("crash left stale room state: %+v", failed)
	}
	if _, err := m.Redeem(old.MatchID, old.ReportToken, ready.ConnectToken); !errors.Is(err, ErrConflict) {
		t.Fatalf("stale credentials: %v", err)
	}
	if got := m.Stats(); got != (Stats{QueuedPlayers: 1, MatchesStarted: 1, MatchesFailed: 1}) {
		t.Fatalf("after crash: %+v", got)
	}
	// 端口池只有一个号码。复用成功说明后台已交还端口。停机时没有上报的房间也只能算一次失败。
	next, err := m.Enqueue(2, policies[0])
	if err != nil || next.Status != "ready" || next.ServerPort != ready.ServerPort || next.MatchID == ready.MatchID {
		t.Fatalf("port reuse: %+v, %v", next, err)
	}
	m.Close()
	if got := m.Stats(); got != (Stats{MatchesStarted: 2, MatchesFailed: 2}) {
		t.Fatalf("after close: %+v", got)
	}
}

// 用两条通道精确控制假数据库的写入时机，不需要依靠睡眠猜测哪个请求先到。
type pausedStore struct {
	memoryStore
	entered chan struct{}
	resume  chan struct{}
}

func (s *pausedStore) SaveReport(report db.Report) error {
	close(s.entered)
	<-s.resume
	return s.memoryStore.SaveReport(report)
}

func TestReportDoesNotBlockLobby(t *testing.T) {
	store := &pausedStore{entered: make(chan struct{}), resume: make(chan struct{})}
	launcher := &memoryLauncher{}
	m := NewWithDeps(store, launcher, spawner.Config{}, 27100, 27100, nil)
	defer m.Close()
	resume := sync.OnceFunc(func() { close(store.resume) })
	defer resume()
	ticket, err := m.Enqueue(1, Policy{MinHumans: 1})
	if err != nil {
		t.Fatal(err)
	}
	report := db.Report{MatchID: ticket.MatchID, MapName: ticket.MapID, MapCRC64: ticket.MapCRC64,
		Players: []db.PlayerStats{{UserID: 1}}}
	secret := launcher.request.ReportToken
	first := make(chan error, 1)
	go func() { first <- m.Report(secret, report) }()
	select {
	case <-store.entered:
	case err := <-first:
		t.Fatalf("report returned before saving: %v", err)
	}
	// 此时只有上报任务在运行。如果它仍占着大厅锁，就立即报错，不让测试卡死。
	if !m.mu.TryLock() {
		t.Fatal("database write held the lobby lock")
	}
	m.mu.Unlock()
	if _, err := m.Enqueue(2, Policy{MinHumans: 2}); err != nil {
		t.Fatal(err)
	}
	if got := m.Stats(); got != (Stats{QueuedPlayers: 1, ActiveRooms: 1, MatchesStarted: 1}) {
		t.Fatalf("pending save: %+v", got)
	}
	// 重复战报和进程退出同时到达。两者都要等第一次写入结束，最终只存一次、只算一场。
	repeat := make(chan error, 1)
	go func() { repeat <- m.Report(secret, report) }()
	launcher.room.Kill()
	resume()
	if err := <-first; err != nil {
		t.Fatal(err)
	}
	if err := <-repeat; !errors.Is(err, ErrConflict) {
		t.Fatalf("duplicate report: %v", err)
	}
	m.wg.Wait()
	if got := m.Stats(); got != (Stats{QueuedPlayers: 1, MatchesStarted: 1, MatchesFinished: 1}) ||
		len(store.reports) != 1 || m.Ticket(1).Status != "finished" {
		t.Fatalf("after commit: %+v", got)
	}
}

// 注入一次意外故障。HTTP 层能接住 panic 的前提是匹配器仍能正常解锁，不能留下永远等不到的票。
type panicLauncher struct{ memoryLauncher }

func (l *panicLauncher) Start(cfg spawner.Config, req spawner.Request) (RoomHandle, error) {
	if len(l.probes) == 1 {
		panic("simulated launch panic")
	}
	return l.memoryLauncher.Start(cfg, req)
}

func TestLaunchPanicRollsBack(t *testing.T) {
	m := NewWithDeps(&memoryStore{}, &panicLauncher{}, spawner.Config{}, 27100, 27100, nil)
	defer m.Close()
	p := Policy{MinHumans: 1}
	func() {
		defer func() {
			if got := recover(); got != "simulated launch panic" {
				t.Fatalf("unexpected panic: %v", got)
			}
		}()
		_, _ = m.Enqueue(1, p)
	}()
	if m.Ticket(1).Status != "failed" || m.Stats() != (Stats{MatchesFailed: 1}) || len(m.issued) != 0 {
		t.Fatal("panic left a pending reservation")
	}
	if got, err := m.Enqueue(1, p); err != nil || got.Status != "ready" {
		t.Fatalf("retry after panic: %+v, %v", got, err)
	}
}
