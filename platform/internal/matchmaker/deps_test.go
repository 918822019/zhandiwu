package matchmaker

import (
	"cmp"
	"errors"
	"slices"
	"sync"
	"testing"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

// 假存档只在内存里保存配装和战报。保留每一次写入，才能发现同一局被重复结算。
type memoryStore struct {
	loadouts map[int64]db.Loadout
	reports  []db.Report
	saveErr  error
}

func (s *memoryStore) Loadout(id int64) (db.Loadout, error) {
	// 没配过装备的账号返回零值，等同于刚注册的玩家。
	return s.loadouts[id], nil
}

func (s *memoryStore) SaveReport(report db.Report) error {
	if s.saveErr != nil {
		return s.saveErr
	}
	s.reports = append(s.reports, report)
	return nil
}

// 关闭通道就表示房间退出。测试和平台收尾时都可能调用 Kill，sync.Once 保证只关一次。
type heldRoom struct {
	info    RoomInfo
	done    chan struct{}
	once    sync.Once
	exitErr error // 关闭 done 前写入，等待者收到退出通知后就能安全读取。
}

func newHeldRoom(crc string) *heldRoom {
	return &heldRoom{info: RoomInfo{MapCRC64: crc, PID: 42, Node: 1}, done: make(chan struct{})}
}

func (r *heldRoom) Info() RoomInfo { return r.info }
func (r *heldRoom) Wait() error    { <-r.done; return r.exitErr }
func (r *heldRoom) Kill()          { r.once.Do(func() { close(r.done) }) }

// 端口在这里仅仅是一个数字。记下每次探测和最后一次开房请求，不去绑定 UDP 或启动进程。
type memoryLauncher struct {
	probes   []int
	request  spawner.Request
	room     *heldRoom
	startErr error
}

func (l *memoryLauncher) FreePort(port int) bool {
	l.probes = append(l.probes, port)
	return true
}

func (l *memoryLauncher) Start(_ spawner.Config, req spawner.Request) (RoomHandle, error) {
	l.request = req
	if l.startErr != nil {
		return nil, l.startErr
	}
	// 内置地图没有指定文件时，使用假房间自己报告的校验值。
	l.room = newHeldRoom(cmp.Or(req.MapCRC64, "00000000000000ff"))
	return l.room, nil
}

// 让训练场默认使用双人模式，其他地图也可以手动选择它。每张地图的校验值都不同。
type memoryMaps map[string]catalog.MapEntry

func (maps memoryMaps) HasMap(id string) bool {
	_, ok := maps[id]
	return ok
}

func (maps memoryMaps) Map(id string) (catalog.MapEntry, bool) {
	entry, ok := maps[id]
	return entry, ok
}

func (maps memoryMaps) MapAsset(id string, _ bool) (string, string) {
	return maps[id].SMAPV2Path, maps[id].CRC64V2
}

func (memoryMaps) DefaultModeID() string { return "conquest_standard" }

func (memoryMaps) Mode(id string) (catalog.ModeEntry, bool) {
	switch id {
	case "conquest_standard":
		return catalog.ModeEntry{ID: id, StartingTickets: 200, SquadSize: 4}, true
	case "duo":
		return catalog.ModeEntry{ID: id, StartingTickets: 350, SquadSize: 2}, true
	}
	return catalog.ModeEntry{}, false
}

func TestInjectedMatchLifecycle(t *testing.T) {
	store := &memoryStore{loadouts: map[int64]db.Loadout{
		1: {PrimaryWeaponID: 1, GadgetID: 2, PerkFlags: 5},
		2: {PrimaryWeaponID: 2, GadgetID: 1, PerkFlags: 8},
	}}
	launcher := &memoryLauncher{}
	// 三局只给一个端口。上一局没有交还端口，下一局就无法启动。
	const port = 27100
	cfg := spawner.Config{ServerIP: "127.0.0.1", ForceMapV2: true}
	m := NewWithDeps(store, launcher, cfg, port, port, nil)
	defer m.Close()
	maps := memoryMaps{
		"rotterdam_greybox": {DefaultMode: "conquest_standard", SMAPV2Path: "port.simmap", CRC64V2: "000000000000000a"},
		"proving_ground":    {DefaultMode: "duo", SMAPV2Path: "range.simmap", CRC64V2: "000000000000000b"},
		"dockyard_depot":    {DefaultMode: "conquest_standard", SMAPV2Path: "depot.simmap", CRC64V2: "000000000000000c"},
	}
	m.rules = maps
	for i, tc := range []struct {
		mapID, modeID, wantMode string
	}{
		{"rotterdam_greybox", "", "conquest_standard"},
		{"proving_ground", "", "duo"},
		{"dockyard_depot", "duo", "duo"},
	} {
		policy := Policy{MinHumans: 2, FillBots: 6, MapID: tc.mapID, ModeID: tc.modeID}
		first, err := m.Enqueue(1, policy)
		if err != nil || first.Status != "queued" || first.QueuedPlayers != 1 || first.ModeID != tc.wantMode {
			t.Fatalf("%s: first enqueue = %+v, %v", tc.mapID, first, err)
		}
		// 第二人明确填写模式，也应该与已选中同一默认模式的玩家排到一起。
		policy.ModeID = tc.wantMode
		second, err := m.Enqueue(2, policy)
		if err != nil || second.Status != "ready" {
			t.Fatalf("%s: second enqueue = %+v, %v", tc.mapID, second, err)
		}
		req := launcher.request
		asset := maps[tc.mapID]
		mode, _ := maps.Mode(tc.wantMode)
		if req.MapName != tc.mapID || req.MapPath != asset.SMAPV2Path || req.MapCRC64 != asset.CRC64V2 ||
			req.ModeID != tc.wantMode || req.Mode != mode || req.Port != port || req.Bots != 6 ||
			req.MatchID == "" || req.ReportToken == "" || len(req.Players) != 2 {
			t.Fatalf("unexpected room request: %+v", req)
		}
		report := db.Report{MatchID: req.MatchID, MapName: tc.mapID, MapCRC64: asset.CRC64V2, ModeID: tc.wantMode}
		for slot, ticket := range []Ticket{m.Ticket(1), second} {
			id := int64(slot + 1)
			loadout := store.loadouts[id]
			if ticket.AssignedWeapon != loadout.PrimaryWeaponID || ticket.GadgetID != loadout.GadgetID || ticket.PerkFlags != loadout.PerkFlags {
				t.Fatalf("user %d: ticket %+v does not match loadout %+v", id, ticket, loadout)
			}
			if ticket.Status != "ready" || ticket.MatchID != req.MatchID || ticket.SlotID != slot ||
				ticket.MapID != tc.mapID || ticket.MapCRC64 != asset.CRC64V2 || ticket.ModeID != tc.wantMode ||
				ticket.ServerIP != cfg.ServerIP || ticket.ServerPort != port || ticket.ProcessID != 42 ||
				ticket.NUMANode != 1 || ticket.ConnectToken == "" {
				t.Fatalf("user %d: bad ticket %+v", id, ticket)
			}
			player, err := m.Redeem(req.MatchID, req.ReportToken, ticket.ConnectToken)
			if err != nil || player.UserID != id || player != req.Players[slot] {
				t.Fatalf("user %d: redeem = %+v, %v", id, player, err)
			}
			if _, err := m.Redeem(req.MatchID, req.ReportToken, ticket.ConnectToken); !errors.Is(err, ErrConflict) {
				t.Fatalf("user %d: duplicate redemption = %v", id, err)
			}
			report.Players = append(report.Players, db.PlayerStats{UserID: id, SlotID: slot, Captures: int64(slot + 1)})
		}
		// 第一次写入失败时，仍应允许房间用同一份战报重试。
		store.saveErr = errors.New("temporary write failure")
		if err := m.Report(req.ReportToken, report); !errors.Is(err, store.saveErr) || m.Ticket(1).Status != "ready" {
			t.Fatalf("failed save changed the ticket: %v", err)
		}
		store.saveErr = nil
		if err := m.Report(req.ReportToken, report); err != nil {
			t.Fatal(err)
		}
		if err := m.Report(req.ReportToken, report); !errors.Is(err, ErrConflict) || len(store.reports) != i+1 {
			t.Fatalf("duplicate report = %v, saved %d reports", err, len(store.reports))
		}
		saved := store.reports[i]
		if saved.MatchID != req.MatchID || saved.MapName != tc.mapID || saved.ModeID != tc.wantMode ||
			saved.MapCRC64 != asset.CRC64V2 || len(saved.Players) != 2 || saved.Players[1].Captures != 2 ||
			m.Ticket(1).Status != "reported" || m.Ticket(2).Status != "reported" {
			t.Fatalf("unexpected result before room exit: %+v", saved)
		}
		// 等后台收尾完成后再查票和端口，不用猜测它需要多少毫秒。
		launcher.room.Kill()
		m.wg.Wait()
		for _, id := range []int64{1, 2} {
			if got := m.Ticket(id); got.Status != "finished" || got.ConnectToken != "" {
				t.Fatalf("user %d after room exit: %+v", id, got)
			}
		}
		if len(m.ports) != 0 || len(m.issued) != 0 || len(m.matches) != 0 {
			t.Fatalf("%s left a reservation behind", tc.mapID)
		}
	}
}

func TestInjectedStartFailureAndRetry(t *testing.T) {
	cause := errors.New("room failed to start")
	launcher := &memoryLauncher{startErr: cause}
	const port = 27100
	m := NewWithDeps(&memoryStore{}, launcher, spawner.Config{}, port, port, nil)
	defer m.Close()
	policy := Policy{MinHumans: 2}
	if _, err := m.Enqueue(1, policy); err != nil {
		t.Fatal(err)
	}
	if _, err := m.Enqueue(2, policy); !errors.Is(err, ErrUnavailable) || !errors.Is(err, cause) {
		t.Fatalf("start error = %v", err)
	}
	if got := m.Stats(); got != (Stats{MatchesFailed: 1}) {
		t.Fatalf("two failed tickets should count as one failed match: %+v", got)
	}
	// 启动器确实拿到了名单，失败发生在端口和入场令牌都已分配之后。
	failed := launcher.request
	if failed.Port != port || len(failed.Players) != 2 || len(m.ports) != 0 || len(m.issued) != 0 ||
		len(m.matches) != 0 || len(m.queues) != 0 {
		t.Fatalf("incomplete rollback after start on port %d", failed.Port)
	}
	for _, id := range []int64{1, 2} {
		got := m.Ticket(id)
		if got.Status != "failed" || got.Error != ErrUnavailable.Error() || got.ConnectToken != "" || got.ServerPort != 0 {
			t.Fatalf("user %d after failed start: %+v", id, got)
		}
	}
	// 同一批玩家重试应拿到新凭据，旧房间仍不能验票。
	launcher.startErr = nil
	if first, err := m.Enqueue(1, policy); err != nil || first.Status != "queued" || first.QueuedPlayers != 1 {
		t.Fatalf("first retry: %+v, %v", first, err)
	}
	second, err := m.Enqueue(2, policy)
	if err != nil || second.Status != "ready" || second.ServerPort != port || second.MatchID == failed.MatchID ||
		!slices.Equal(launcher.probes, []int{port, port}) {
		t.Fatalf("retry: %+v, probes %v, %v", second, launcher.probes, err)
	}
	first := m.Ticket(1)
	if first.Status != "ready" || first.MatchID != second.MatchID || first.ConnectToken == failed.Players[0].ConnectToken {
		t.Fatalf("first player did not get a fresh ticket: %+v", first)
	}
	if _, err := m.Redeem(failed.MatchID, failed.ReportToken, failed.Players[0].ConnectToken); !errors.Is(err, ErrUnauthorized) {
		t.Fatalf("failed room credentials: %v", err)
	}
}

func TestInjectedPartyLeaveAndRematch(t *testing.T) {
	launcher := &memoryLauncher{}
	m := NewWithDeps(&memoryStore{}, launcher, spawner.Config{}, 27100, 27101, nil)
	defer m.Close()
	party, err := m.CreateParty(1, "")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := m.JoinParty(2, party.PartyID); err != nil {
		t.Fatal(err)
	}
	// 两个人都放弃旧票，但不退出派对。即使旧房间一直不退出，他们也能一起再开一局。
	play := func() (Ticket, Ticket) {
		t.Helper()
		p := Policy{MinHumans: 2}
		if got, err := m.Enqueue(1, p); err != nil || got.Status != "queued" {
			t.Fatalf("leader: %+v, %v", got, err)
		}
		b, err := m.Enqueue(2, p)
		a := m.Ticket(1)
		if err != nil || a.Status != "ready" || b.Status != "ready" || a.MatchID != b.MatchID ||
			a.TeamID != b.TeamID || a.SquadID != b.SquadID {
			t.Fatalf("party tickets: %+v, %+v, %v", a, b, err)
		}
		return a, b
	}
	a, b := play()
	old := launcher.request
	for i, ticket := range []Ticket{a, b} {
		id := int64(i + 1)
		if err := m.Leave(id); err != nil || m.Ticket(id).Status != "idle" || m.Party(id).PartyID != party.PartyID {
			t.Fatalf("user %d: leave = %v", id, err)
		}
		if _, err := m.Redeem(old.MatchID, old.ReportToken, ticket.ConnectToken); !errors.Is(err, ErrConflict) {
			t.Fatalf("user %d: old token = %v", id, err)
		}
	}
	nextA, nextB := play()
	if nextA.MatchID == a.MatchID || nextA.ServerPort == a.ServerPort {
		t.Fatal("new match reused an active room")
	}
	// 旧战报仍可保存，但不能把新一局的 ready 票改成 reported。
	report := db.Report{MatchID: a.MatchID, MapName: a.MapID, MapCRC64: a.MapCRC64,
		Players: []db.PlayerStats{{UserID: 1, SlotID: a.SlotID}, {UserID: 2, SlotID: b.SlotID}}}
	if err := m.Report(old.ReportToken, report); err != nil || m.Ticket(1) != nextA || m.Ticket(2) != nextB {
		t.Fatalf("late report changed new tickets: %v", err)
	}
}
