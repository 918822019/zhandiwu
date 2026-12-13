package matchmaker

import (
	"cmp"
	"errors"
	"slices"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

var ErrPartyNotFound = errors.New("party not found")

// 邀请码只在大厅使用。成员按加入时间排列，队长退出后由下一位接任。
type Party struct {
	PartyID   string  `json:"party_id"`
	LeaderID  int64   `json:"leader_id"`
	Members   []int64 `json:"members"`
	ModeID    string  `json:"mode_id"`
	SquadSize int     `json:"squad_size"`
}

// 成员列表单独复制，避免 HTTP 层读取时正好有其他人加入。
func (p Party) snapshot() Party {
	p.Members = slices.Clone(p.Members)
	return p
}

// 玩家没有指定模式时，先看这张地图的默认模式，再看整个目录的默认模式。
func (m *Manager) resolveMode(mapID, modeID string) (catalog.ModeEntry, bool) {
	if modeID == "" {
		if selected, ok := m.rules.Map(cmp.Or(mapID, m.cfg.MapName)); ok {
			modeID = selected.DefaultMode
		}
	}
	return m.rules.Mode(cmp.Or(modeID, m.rules.DefaultModeID(), "conquest_standard"))
}

func (m *Manager) Party(id int64) Party {
	m.mu.Lock()
	defer m.mu.Unlock()
	if p := m.membership[id]; p != nil {
		return p.snapshot()
	}
	return Party{Members: []int64{}}
}

// 入队后再改组会让等待名单和实际队友不一致，先取消排队才能加入新派对。
func (m *Manager) canJoinLocked(id int64) bool {
	e := m.entries[id]
	return m.membership[id] == nil && (e == nil || e.ticket.Status != "queued")
}

func (m *Manager) CreateParty(id int64, modeID string) (Party, error) {
	mode, ok := m.resolveMode("", modeID)
	if !ok {
		return Party{}, ErrInvalid
	}
	code, err := db.RandomHex(8)
	if err != nil {
		return Party{}, err
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	if !m.canJoinLocked(id) || m.parties[code] != nil {
		return Party{}, ErrConflict
	}
	p := &Party{PartyID: code, LeaderID: id, Members: []int64{id}, ModeID: mode.ID, SquadSize: mode.SquadSize}
	m.parties[code], m.membership[id] = p, p
	return p.snapshot(), nil
}

func (m *Manager) JoinParty(id int64, code string) (Party, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if code == "" {
		return Party{}, ErrInvalid
	}
	p := m.parties[code]
	if p == nil {
		return Party{}, ErrPartyNotFound
	}
	// 同一个人重复点击加入，不会占用两个名额。
	if m.membership[id] == p {
		return p.snapshot(), nil
	}
	if !m.canJoinLocked(id) || len(p.Members) >= p.SquadSize {
		return Party{}, ErrConflict
	}
	p.Members = append(p.Members, id)
	m.membership[id] = p
	return p.snapshot(), nil
}

func (m *Manager) LeaveParty(id int64) {
	m.mu.Lock()
	defer m.mu.Unlock()
	p := m.membership[id]
	if p == nil {
		return
	}
	// 仍在等人时撤销原来的组队请求。已开房的名单已经固定，退出派对不会中断比赛。
	if e := m.entries[id]; e != nil && e.starting == nil {
		m.cancelLocked(e)
	}
	delete(m.membership, id)
	i := slices.Index(p.Members, id)
	p.Members = slices.Delete(p.Members, i, i+1)
	if len(p.Members) == 0 {
		delete(m.parties, p.PartyID)
		return
	}
	p.LeaderID = p.Members[0]
}

// 先按邀请码收集槽号。散人各自成组，按入队顺序打破平局，所以全是散人时仍按槽号奇偶分队。
// 房内只传数字小队号，其他玩家拿不到邀请码。旧版私有队列超过一支小队时按模式人数分组。
func assignSquads(entries []*entry, players []spawner.Player, size int) {
	var groups [][]int
	index := make(map[string]int)
	for slot, e := range entries {
		key := e.policy.SquadID
		group, found := index[key]
		if key == "" || !found || len(groups[group]) >= size {
			group = len(groups)
			index[key] = group
			groups = append(groups, nil)
		}
		groups[group] = append(groups[group], slot)
	}
	// 大组先选人数较少的一方，再由散人补空位，避免小队被拆到对面。
	slices.SortStableFunc(groups, func(a, b []int) int { return len(b) - len(a) })
	var counts [2]int
	var squads [2][]int
	for _, slots := range groups {
		team := 0
		if counts[0] > counts[1] {
			team = 1
		}
		squad := 0
		for squad < len(squads[team]) && squads[team][squad]+len(slots) > size {
			squad++
		}
		if squad == len(squads[team]) {
			squads[team] = append(squads[team], 0)
		}
		squads[team][squad] += len(slots)
		counts[team] += len(slots)
		for _, slot := range slots {
			players[slot].TeamID, players[slot].SquadID = team, squad
		}
	}
}
