package matchmaker

import (
	"errors"
	"strconv"
	"sync"
	"testing"

	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

func TestPartyRosterAndLeave(t *testing.T) {
	// 前两位玩家使用有效配装，第三位玩家的旧存档里有已经下架的装备。
	store := &memoryStore{loadouts: map[int64]db.Loadout{
		1: {PrimaryWeaponID: 1, GadgetID: 3, PerkFlags: 13},
		2: {PrimaryWeaponID: 1, GadgetID: 3, PerkFlags: 13},
		3: {PrimaryWeaponID: 9, GadgetID: 10, PerkFlags: 16},
	}}
	launcher := &memoryLauncher{}
	m := NewWithDeps(store, launcher, spawner.Config{ServerIP: "127.0.0.1"}, 27100, 27101, nil)
	defer m.Close()
	p, err := m.CreateParty(1, "")
	if err != nil || p.PartyID == "" || p.SquadSize != 4 {
		t.Fatalf("create: %+v %v", p, err)
	}
	if _, err = m.JoinParty(2, p.PartyID); err != nil {
		t.Fatal(err)
	}
	p.Members[0] = 99
	if m.Party(2).Members[0] != 1 {
		t.Fatal("party shared its member list")
	}
	policy := Policy{MinHumans: 3, FillBots: 5}
	if _, err = m.Enqueue(1, Policy{ModeID: "bad"}); !errors.Is(err, ErrInvalid) {
		t.Fatal(err)
	}
	if _, err = m.Enqueue(1, policy); err != nil {
		t.Fatal(err)
	}
	if _, err = m.Enqueue(2, Policy{MinHumans: 2}); !errors.Is(err, ErrConflict) {
		t.Fatal("accepted conflicting party policy")
	}
	if _, err = m.Enqueue(2, policy); err != nil {
		t.Fatal(err)
	}
	if _, err = m.Enqueue(3, policy); err != nil {
		t.Fatal(err)
	}
	a, b, c := m.Ticket(1), m.Ticket(2), m.Ticket(3)
	if a.Status != "ready" || b.TeamID != a.TeamID || b.SquadID != a.SquadID || c.TeamID == a.TeamID ||
		a.ModeID != "conquest_standard" || b.MatchID != a.MatchID || c.MatchID != a.MatchID {
		t.Fatalf("tickets: %+v %+v %+v", a, b, c)
	}
	if a.GadgetID != 3 || a.PerkFlags != 13 || a.AssignedWeapon != 1 || c.GadgetID != 0 || c.PerkFlags != 0 || c.AssignedWeapon != 0 {
		t.Fatal("loadout did not respect catalog")
	}
	req := launcher.request
	if req.ModeID != a.ModeID || req.Mode.SquadSize != 4 || req.Mode.StartingTickets <= 0 {
		t.Fatalf("mode: %+v", req.Mode)
	}
	for _, ticket := range []Ticket{a, b, c} {
		player := req.Players[ticket.SlotID]
		if player.TeamID != ticket.TeamID || player.SquadID != ticket.SquadID || player.ConnectToken != ticket.ConnectToken ||
			player.GadgetID != ticket.GadgetID || player.PerkFlags != ticket.PerkFlags {
			t.Fatal("roster differs from ticket")
		}
	}
	room, ok := m.Room(a.MatchID)
	if !ok || room.ModeID != a.ModeID || room.Status != "ready" || room.StartedAt <= 0 || room.MaxPlayers != 64 ||
		room.StartedAt != a.StartedAt || room.ServerIP != a.ServerIP || room.Port != a.ServerPort || room.MapCRC64 != a.MapCRC64 {
		t.Fatalf("room: %+v", room)
	}
	for _, next := range []Policy{{MinHumans: 2, FillBots: 5}, {MinHumans: 3, FillBots: 6}, {MinHumans: 3, FillBots: 5, SquadID: "other"}} {
		if _, err := m.Enqueue(1, next); !errors.Is(err, ErrConflict) {
			t.Errorf("changed ready policy %+v: %v", next, err)
		}
	}
	if again, err := m.Enqueue(1, policy); err != nil || again != a {
		t.Fatal("lost ready ticket")
	}
	if err := m.Leave(1); err != nil || m.Ticket(1).Status != "idle" {
		t.Fatal("leave failed")
	}
	if _, err := m.Redeem(a.MatchID, req.ReportToken, a.ConnectToken); !errors.Is(err, ErrConflict) {
		t.Fatal("old token still works")
	}
	m.LeaveParty(1)
	if m.Party(2).LeaderID != 2 {
		t.Fatal("leader not transferred")
	}
	if _, err := m.Enqueue(1, Policy{}); err != nil {
		t.Fatal(err)
	}
	// 旧战报不带模式和队号，平台应按开局名单补齐，平局仍然可以结算。
	report := db.Report{MatchID: a.MatchID, MapName: a.MapID, MapCRC64: "ff", WinnerTeam: 255,
		Players: []db.PlayerStats{{UserID: 2, SlotID: 1}, {UserID: 1}, {UserID: 3, SlotID: 2}}}
	if err := m.Report(req.ReportToken, report); err != nil {
		t.Fatal(err)
	}
	if len(store.reports) != 1 || len(store.reports[0].Players) != 3 {
		t.Fatalf("incomplete party report: %+v", store.reports)
	}
	saved := store.reports[0]
	if saved.ModeID != a.ModeID || saved.Players[0].TeamID == nil || *saved.Players[0].TeamID != b.TeamID ||
		report.Players[0].TeamID != nil {
		t.Fatal("bad report normalization")
	}
	if room, _ := m.Room(a.MatchID); room.Status != "reported" {
		t.Fatal(room)
	}
	launcher.room.Kill()
	m.wg.Wait()
	if m.Ticket(1).Status != "queued" || m.Ticket(2).Status != "finished" || len(m.issued) != 0 {
		t.Fatal("old room damaged queue or leaked credentials")
	}
	if _, ok := m.Room(a.MatchID); ok {
		t.Fatal("closed room is still visible")
	}
	if !errors.Is(m.Leave(1), ErrConflict) || !m.Cancel(1) || m.Leave(2) != nil || m.Ticket(2).Status != "idle" {
		t.Fatal("unexpected leave state")
	}
}

func TestPartyMembershipLimit(t *testing.T) {
	m := New(nil, spawner.Config{}, 1, 1)
	defer m.Close()
	if _, err := m.CreateParty(1, "bad"); !errors.Is(err, ErrInvalid) {
		t.Fatal(err)
	}
	p, _ := m.CreateParty(1, "")
	// 多人同时点邀请链接，只有前三位能和队长组成四人小队。
	var wg sync.WaitGroup
	for id := int64(2); id < 22; id++ {
		wg.Add(1)
		go func() { defer wg.Done(); _, _ = m.JoinParty(id, p.PartyID) }()
	}
	wg.Wait()
	full := m.Party(1)
	if len(full.Members) != 4 || len(m.membership) != 4 {
		t.Fatal(full)
	}
	if _, err := m.JoinParty(1, p.PartyID); err != nil {
		t.Fatal(err)
	}
	if _, err := m.Enqueue(1, Policy{}); err != nil {
		t.Fatal(err)
	}
	for _, id := range full.Members {
		m.LeaveParty(id)
	}
	if m.Ticket(1).Status != "idle" || len(m.parties) != 0 || len(m.membership) != 0 {
		t.Fatal("party cleanup failed")
	}
	if _, err := m.JoinParty(22, p.PartyID); !errors.Is(err, ErrPartyNotFound) {
		t.Fatal("old code accepted")
	}
}

func TestReportModesTeamsAndDraws(t *testing.T) {
	m, r, _ := pendingMatch()
	r.mode, _ = m.rules.Mode("conquest_standard")
	r.room = newHeldRoom("00000000000000ff")
	for _, winner := range []int{-1, 0, 1, 2, 3, 255, 256} {
		report := db.Report{MapName: r.mapID, MapCRC64: "ff", WinnerTeam: winner, Players: []db.PlayerStats{{UserID: 1}}}
		valid := winner == 0 || winner == 1 || winner == 2 || winner == 255
		if err := m.validateReportLocked(r, &report); (err == nil) != valid {
			t.Errorf("winner=%d: %v", winner, err)
		}
	}
	wrong := 1
	report := db.Report{MapName: r.mapID, MapCRC64: "ff", Players: []db.PlayerStats{{UserID: 1, TeamID: &wrong}}}
	if !errors.Is(m.validateReportLocked(r, &report), ErrInvalid) {
		t.Fatal("accepted wrong team")
	}
	report.Players[0].TeamID = nil
	report.ModeID = "other"
	if !errors.Is(m.validateReportLocked(r, &report), ErrInvalid) {
		t.Fatal("accepted wrong mode")
	}
}

func TestBoundedMatchHistory(t *testing.T) {
	m := New(nil, spawner.Config{}, 1, 1)
	defer m.Close()
	// 同一账号换成新票之后，再让它的旧票被淘汰。
	old := &entry{id: 1, ticket: Ticket{Status: "failed"}}
	m.rememberLocked(old)
	if _, err := m.Enqueue(1, Policy{}); err != nil {
		t.Fatal(err)
	}
	for id := int64(2); id <= maxCompleted+2; id++ {
		e := &entry{id: id, ticket: Ticket{Status: "finished"}}
		m.entries[id] = e
		m.rememberLocked(e)
	}
	if len(m.entries) != maxCompleted+1 || m.Ticket(1).Status != "queued" || m.Ticket(2).Status != "idle" {
		t.Fatal("wrong ticket evicted")
	}
	// 使用已退出的假房间，验证旧凭据先入先出，不需要实际启动上千个进程。
	room := newHeldRoom("00000000000000ff")
	room.Kill()
	for i := 0; i <= maxEnded; i++ {
		m.wg.Add(1)
		m.reap(&match{id: strconv.Itoa(i), secret: "test", room: room})
	}
	if len(m.ended) != maxEnded || m.ended["0"] != "" || m.ended["1"] != "test" {
		t.Fatal("wrong room evicted")
	}
}
