package api

import (
	"encoding/json"
	"errors"
	"fmt"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
	"platform_srv/internal/spawner"
)

// 三个假服务自己实现全部接口。以后接口新增方法，编译时就会提醒我们补上。
// 只在内存里保存一个测试账号。记录写入次数，能发现无效请求是否绕过了配装检查。
type memoryAccounts struct {
	password string
	loadout  db.Loadout
	writes   int
	sort     string
	limit    int
	err      error
}

func (a *memoryAccounts) Login(name, password string) (int64, db.Loadout, error) {
	if name != "小林" || password != a.password {
		return 0, db.Loadout{}, fmt.Errorf("login: %w", db.ErrCredentials)
	}
	return 27, a.loadout, nil
}

func (a *memoryAccounts) Account(id int64) (db.Account, error) {
	if id != 27 {
		return db.Account{}, db.ErrNotFound
	}
	return db.Account{UserID: id, Username: "小林", CreatedAt: 123}, a.err
}

func (a *memoryAccounts) ChangePassword(id int64, oldPassword, newPassword string) error {
	if id != 27 || oldPassword != a.password {
		return fmt.Errorf("change password: %w", db.ErrCredentials)
	}
	if a.err != nil {
		return a.err
	}
	a.password = newPassword
	return nil
}

func (a *memoryAccounts) Loadout(id int64) (db.Loadout, error) {
	if id != 27 {
		return db.Loadout{}, errors.New("unknown account")
	}
	return a.loadout, nil
}

func (a *memoryAccounts) PutLoadout(id int64, l db.Loadout) (db.Loadout, error) {
	if _, err := a.Loadout(id); err != nil {
		return db.Loadout{}, err
	}
	a.writes++
	a.loadout = l
	return l, nil
}

func (a *memoryAccounts) GetProfileHistory(id int64, limit int) (string, db.CareerSummary, []db.MatchHistoryItem, error) {
	if id != 27 {
		return "", db.CareerSummary{}, nil, fmt.Errorf("profile: %w", db.ErrNotFound)
	}
	if limit != 1 {
		return "", db.CareerSummary{}, nil, errors.New("unexpected history query")
	}
	return "小林", db.CareerSummary{Matches: 2}, []db.MatchHistoryItem{{MatchID: "latest"}}, nil
}

// 记录实际收到的参数，检查 HTTP 层有没有先处理默认值和条数上限。
func (a *memoryAccounts) Leaderboard(sort string, limit int) ([]db.LeaderboardEntry, error) {
	a.sort, a.limit = sort, limit
	if sort == "unknown" {
		return nil, fmt.Errorf("rank: %w", db.ErrInvalidSort)
	}
	return []db.LeaderboardEntry{{Rank: 1, UserID: 27, Username: "小林"}}, a.err
}

func (a *memoryAccounts) MatchDetail(id string) (db.MatchDetail, error) {
	if id != "latest" {
		return db.MatchDetail{}, fmt.Errorf("detail: %w", db.ErrNotFound)
	}
	return db.MatchDetail{MatchID: id, MapName: "island", ModeID: "training"}, a.err
}

// 故意选用内置目录没有的编号和技能位，便于发现接口是否绕过了传入的目录。
type memoryCatalog struct{}

func (memoryCatalog) HasWeapon(id int64) bool { return id == 7 }
func (memoryCatalog) WeaponsCRC64() string    { return "000000000000000a" }
func (memoryCatalog) Weapons() []catalog.WeaponEntry {
	return []catalog.WeaponEntry{{ID: 7, Slug: "sample"}}
}
func (memoryCatalog) HasGadget(id int64) bool { return id == 8 }
func (memoryCatalog) Gadgets() []catalog.GadgetEntry {
	return []catalog.GadgetEntry{{ID: 8, Slug: "compass"}}
}
func (memoryCatalog) ValidPerkFlags(flags int64) bool { return flags == 0 || flags == 32 }
func (memoryCatalog) Perks() []catalog.PerkEntry {
	return []catalog.PerkEntry{{Bit: 5, Mask: 32, Slug: "scout"}}
}
func (memoryCatalog) DefaultMapID() string { return "island" }
func (memoryCatalog) Maps() []catalog.MapEntry {
	return []catalog.MapEntry{{MapID: "island"}}
}
func (memoryCatalog) DefaultModeID() string { return "training" }
func (memoryCatalog) Modes() []catalog.ModeEntry {
	return []catalog.ModeEntry{{ID: "training"}}
}
func (memoryCatalog) Factions() []catalog.FactionEntry {
	return []catalog.FactionEntry{{Slug: "blue"}}
}

// 由测试指定匹配服务返回的错误，检查 HTTP 层如何把它转成状态码和提示文字。
type memoryMatches struct {
	err    error
	report db.Report
	party  matchmaker.Party
	leftID int64
}

func (*memoryMatches) Catalog() *catalog.Catalog { return nil }
func (*memoryMatches) Rooms() (int, []matchmaker.RoomSummary) {
	return 3, []matchmaker.RoomSummary{{MatchID: "game"}}
}
func (*memoryMatches) Room(id string) (matchmaker.RoomSummary, bool) {
	return matchmaker.RoomSummary{MatchID: id, MapName: "island"}, id == "game"
}

// 假服务只记这名玩家所在的派对。队长变更、匹配分队等规则由匹配包自己测试。
func (m *memoryMatches) Party(id int64) matchmaker.Party {
	if id != 27 {
		return matchmaker.Party{}
	}
	return m.party
}
func (m *memoryMatches) CreateParty(id int64, mode string) (matchmaker.Party, error) {
	if mode != "training" {
		return matchmaker.Party{}, fmt.Errorf("mode: %w", matchmaker.ErrInvalid)
	}
	m.party = matchmaker.Party{PartyID: "mine", LeaderID: id, Members: []int64{id}, ModeID: mode}
	return m.party, nil
}
func (m *memoryMatches) JoinParty(id int64, code string) (matchmaker.Party, error) {
	if code == "" {
		return matchmaker.Party{}, matchmaker.ErrInvalid
	}
	if code != "invite" {
		return matchmaker.Party{}, fmt.Errorf("join: %w", matchmaker.ErrPartyNotFound)
	}
	m.party = matchmaker.Party{PartyID: code, LeaderID: 31, Members: []int64{31, id}}
	return m.party, nil
}
func (m *memoryMatches) LeaveParty(id int64) {
	if id == 27 {
		m.party = matchmaker.Party{Members: []int64{}}
	}
}
func (m *memoryMatches) Leave(id int64) error {
	m.leftID = id
	return m.err
}

func (m *memoryMatches) Enqueue(id int64, p matchmaker.Policy) (matchmaker.Ticket, error) {
	if id != 27 || p.MapID != "island" {
		return matchmaker.Ticket{}, matchmaker.ErrInvalid
	}
	return m.Ticket(id), m.err
}
func (*memoryMatches) Cancel(id int64) bool { return id == 27 }
func (*memoryMatches) Ticket(id int64) matchmaker.Ticket {
	return matchmaker.Ticket{Status: "queued", MapID: "island"}
}
func (*memoryMatches) Redeem(id, secret, token string) (spawner.Player, error) {
	if id != "game" || secret != "room" || token != "entry" {
		return spawner.Player{}, matchmaker.ErrUnauthorized
	}
	return spawner.Player{UserID: 27}, nil
}
func (m *memoryMatches) Report(secret string, r db.Report) error {
	if secret != "room" {
		return matchmaker.ErrUnauthorized
	}
	m.report = r
	return nil
}

// 把请求直接交给路由表，再解析返回的 JSON，整个过程不占用网络端口。
func requestJSON(t *testing.T, h http.Handler, method, path, token, body string, want int) map[string]any {
	t.Helper()
	r := httptest.NewRequest(method, "/api/v1/"+path, strings.NewReader(body))
	if token != "" {
		r.Header.Set("Authorization", "Bearer "+token)
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	var got map[string]any
	if err := json.Unmarshal(w.Body.Bytes(), &got); err != nil || w.Code != want {
		t.Fatalf("%s %s: got %d %s, want %d, JSON error: %v", method, path, w.Code, w.Body, want, err)
	}
	return got
}

func loginPlayer(t *testing.T, h http.Handler) string {
	t.Helper()
	got := requestJSON(t, h, "POST", "auth/login", "", `{"username":" 小林 ","password":"test"}`, 200)
	token, _ := got["session_token"].(string)
	if token == "" || got["user_id"] != float64(27) {
		t.Fatalf("login: %v", got)
	}
	return token
}

// 除了状态码，还要核对错误提示，避免响应里夹带内部错误详情。
func requestError(t *testing.T, h http.Handler, method, path, token, body string, code int, message string) {
	t.Helper()
	got := requestJSON(t, h, method, path, token, body, code)
	if len(got) != 1 || got["error"] != message {
		t.Fatalf("%s %s: got %v, want %q", method, path, got, message)
	}
}

// 假目录和排行榜都只返回一行，先检查数量和类型，再取出这一行的字段。
func onlyRow(t *testing.T, got map[string]any, key string) map[string]any {
	t.Helper()
	rows, _ := got[key].([]any)
	if len(rows) != 1 {
		t.Fatalf("expected one row in %s: %v", key, got)
	}
	row, ok := rows[0].(map[string]any)
	if !ok {
		t.Fatalf("expected an object in %s: %v", key, got)
	}
	return row
}

func TestInjectedCatalogAndLoadout(t *testing.T) {
	accounts := &memoryAccounts{password: "test"}
	h := NewWithServices(accounts, &memoryMatches{}, memoryCatalog{})
	// 登录前就能看到六种清单。getCatalog 还会检查响应头和只读限制。
	for _, tc := range []struct{ name, format, field, value string }{
		{"weapons", catalog.WeaponsFormat, "slug", "sample"},
		{"maps", catalog.MapsFormat, "map_id", "island"},
		{"modes", catalog.ModesFormat, "id", "training"},
		{"factions", catalog.FactionsFormat, "slug", "blue"},
		{"gadgets", catalog.GadgetsFormat, "slug", "compass"},
		{"perks", catalog.PerksFormat, "slug", "scout"},
	} {
		got := getCatalog(t, h, tc.name)
		row := onlyRow(t, got, tc.name)
		if got["format"] != tc.format || row[tc.field] != tc.value {
			t.Fatalf("catalog %s: %v", tc.name, got)
		}
	}
	requestJSON(t, h, "POST", "auth/login", "", `{"username":"小林","password":"wrong"}`, 401)
	const valid = `{"user_id":99,"primary_weapon_id":7,"gadget_id":8,"perk_flags":32}`
	requestJSON(t, h, "PUT", "loadout", "invalid", valid, 401)
	token := loginPlayer(t, h)
	// 请求里故意冒用另一个账号。只有会话中的账号 27 能通过假存储的检查。
	requestJSON(t, h, "PUT", "loadout", token, valid, 200)
	// 每次只改错一个字段。内置目录允许的道具 3 和技能 1 在这份目录里也要被拒绝。
	for _, body := range []string{
		`{"primary_weapon_id":1,"gadget_id":8,"perk_flags":32}`,
		`{"primary_weapon_id":7,"gadget_id":-1,"perk_flags":32}`,
		`{"primary_weapon_id":7,"gadget_id":3,"perk_flags":32}`,
		`{"primary_weapon_id":7,"gadget_id":8,"perk_flags":-1}`,
		`{"primary_weapon_id":7,"gadget_id":8,"perk_flags":1}`,
		`{"primary_weapon_id":7,"gadget_id":8,"perk_flags":33}`,
	} {
		requestError(t, h, "PUT", "loadout", token, body, 400, "invalid loadout")
	}
	got := requestJSON(t, h, "GET", "loadout", token, "", 200)
	if accounts.writes != 1 || got["primary_weapon_id"] != float64(7) || got["gadget_id"] != float64(8) || got["perk_flags"] != float64(32) {
		t.Fatalf("writes=%d, loadout=%v", accounts.writes, got)
	}
	if got := requestJSON(t, h, "GET", "profile/history?limit=1", token, "", 200); got["username"] != "小林" {
		t.Fatalf("profile: %v", got)
	}
}

func TestInjectedAccountSessions(t *testing.T) {
	accounts := &memoryAccounts{password: "test", loadout: db.Loadout{GadgetID: 8}}
	matches := &memoryMatches{party: matchmaker.Party{PartyID: "mine"}}
	h := NewWithServices(accounts, matches, memoryCatalog{})
	first, other := loginPlayer(t, h), loginPlayer(t, h)
	const change = `{"old_password":"test","new_password":"next","refresh_session":true}`
	requestError(t, h, "GET", "auth/me", "", "", 401, "invalid or expired session")
	requestError(t, h, "POST", "auth/password", "", change, 401, "invalid credentials")
	requestError(t, h, "POST", "auth/password", first, `{"old_password":"test"}`, 400, "invalid password")
	requestError(t, h, "POST", "auth/password", first, `{"old_password":"wrong","new_password":"next"}`, 401, "invalid credentials")

	// 模拟改密写入失败。响应不能泄露内部错误，也不能提前废掉其他设备的会话。
	accounts.err = errors.New("private account details")
	requestError(t, h, "POST", "auth/password", first, change, 500, "platform operation failed")
	requestError(t, h, "GET", "auth/me", other, "", 500, "platform operation failed")
	accounts.err = nil
	me := requestJSON(t, h, "GET", "auth/me", other, "", 200)
	loadout, _ := me["loadout"].(map[string]any)
	party, _ := me["party"].(map[string]any)
	if me["user_id"] != float64(27) || me["username"] != "小林" || loadout["gadget_id"] != float64(8) || party["party_id"] != "mine" {
		t.Fatalf("me: %v", me)
	}

	// 换发令牌后，两份旧令牌都要失效。退出登录只接受请求头或正文中的令牌。
	updated := requestJSON(t, h, "POST", "auth/password", first, change, 200)
	next, _ := updated["session_token"].(string)
	if updated["status"] != "updated" || accounts.password != "next" || next == "" {
		t.Fatalf("password update: %v", updated)
	}
	for _, old := range []string{first, other} {
		requestJSON(t, h, "GET", "auth/me", old, "", 401)
	}
	requestError(t, h, "POST", "auth/logout?session_token="+next, "", "", 401, "invalid or expired session")
	requestError(t, h, "POST", "auth/logout", next, "{} {}", 400, "unexpected JSON data")
	requestJSON(t, h, "GET", "auth/me", next, "", 200)
	if got := requestJSON(t, h, "POST", "auth/logout", next, "", 200); got["status"] != "logged_out" {
		t.Fatalf("logout: %v", got)
	}
	requestJSON(t, h, "GET", "auth/me", next, "", 401)
}

func TestInjectedPublicQueries(t *testing.T) {
	accounts := &memoryAccounts{}
	h := NewWithServices(accounts, &memoryMatches{}, memoryCatalog{})
	// 公开查询不用登录。排行榜要把处理过的排序字段和条数交给账号服务。
	for _, tc := range []struct {
		query, sort string
		limit       int
	}{
		{"", "kills", 20},
		{"?sort=wins&limit=101", "wins", 100},
		{"?sort=kd&limit=0", "kd", 1},
	} {
		got := requestJSON(t, h, "GET", "leaderboard"+tc.query, "", "", 200)
		if accounts.sort != tc.sort || accounts.limit != tc.limit {
			t.Fatalf("leaderboard%s: query=(%s, %d)", tc.query, accounts.sort, accounts.limit)
		}
		player := onlyRow(t, got, "players")
		if got["sort"] != tc.sort || got["limit"] != float64(tc.limit) || player["username"] != "小林" {
			t.Fatalf("leaderboard%s: %v", tc.query, got)
		}
	}
	requestError(t, h, "GET", "leaderboard?limit=bad", "", "", 400, "limit must be an integer")
	requestError(t, h, "GET", "leaderboard?sort=unknown", "", "", 400, "invalid sort")
	requestError(t, h, "GET", "profile/0", "", "", 400, "invalid user_id")
	requestError(t, h, "GET", "profile/99", "", "", 404, "player not found")
	requestError(t, h, "GET", "matches/missing", "", "", 404, "match not found")
	requestError(t, h, "GET", "rooms/missing", "", "", 404, "room not found")

	profile := requestJSON(t, h, "GET", "profile/27?limit=1", "", "", 200)
	if profile["username"] != "小林" || profile["loadout"] != nil || profile["party"] != nil {
		t.Fatalf("public profile: %v", profile)
	}
	// 对局详情从历史记录里取，房间详情从匹配服务里取，两个编号故意不同。
	detail := requestJSON(t, h, "GET", "matches/latest", "", "", 200)
	room := requestJSON(t, h, "GET", "rooms/game", "", "", 200)
	if detail["match_id"] != "latest" || detail["mode_id"] != "training" || room["match_id"] != "game" || room["map_name"] != "island" {
		t.Fatalf("match=%v, room=%v", detail, room)
	}
	accounts.err = errors.New("private query details")
	for _, path := range []string{"leaderboard", "matches/latest"} {
		requestError(t, h, "GET", path, "", "", 500, "platform operation failed")
	}
}

func TestInjectedPartyAndLeave(t *testing.T) {
	matches := &memoryMatches{}
	h := NewWithServices(&memoryAccounts{password: "test"}, matches, memoryCatalog{})
	token := loginPlayer(t, h)
	requestError(t, h, "GET", "party", "", "", 401, "invalid or expired session")
	for _, path := range []string{"party/create", "party/join", "party/leave", "matchmaking/leave"} {
		// 网址里带着有效令牌也不能替别人执行操作。正文损坏时要在调用服务前拦下。
		requestError(t, h, "POST", path+"?session_token="+token, "", "{}", 401, "invalid or expired session")
		requestError(t, h, "POST", path, token, "{", 400, "invalid JSON body")
	}
	requestError(t, h, "POST", "party/create", token, `{"mode_id":"unknown"}`, 400, "invalid match data")
	created := requestJSON(t, h, "POST", "party/create", token, `{"user_id":99,"mode_id":"training"}`, 200)
	if created["leader_id"] != float64(27) || created["mode_id"] != "training" || created["party_id"] != "mine" {
		t.Fatalf("create: %v", created)
	}
	if got := requestJSON(t, h, "POST", "party/leave", token, "", 200); got["status"] != "left" || matches.party.PartyID != "" {
		t.Fatalf("leave party: %v", got)
	}
	requestError(t, h, "POST", "party/join", token, "{}", 400, "invalid match data")
	requestError(t, h, "POST", "party/join", token, `{"party_id":"missing"}`, 404, "party not found")
	joined := requestJSON(t, h, "POST", "party/join", token, `{"user_id":99,"party_id":"invite"}`, 200)
	members, _ := joined["members"].([]any)
	if joined["party_id"] != "invite" || len(members) != 2 || members[1] != float64(27) {
		t.Fatalf("join: %v", joined)
	}

	// 退出对局与退出派对是两个操作。匹配服务拒绝时返回冲突，成功后仍能查询原派对。
	matches.err = fmt.Errorf("leave: %w", matchmaker.ErrConflict)
	requestError(t, h, "POST", "matchmaking/leave", token, "", 409, "room state conflict")
	matches.err = nil
	matches.leftID = 0
	body := fmt.Sprintf(`{"user_id":99,"session_token":%q}`, token)
	left := requestJSON(t, h, "POST", "matchmaking/leave", "", body, 200)
	party := requestJSON(t, h, "GET", "party", token, "", 200)
	if left["status"] != "idle" || matches.leftID != 27 || party["party_id"] != "invite" {
		t.Fatalf("leave: user=%d, response=%v, party=%v", matches.leftID, left, party)
	}
}

func TestInjectedMatchService(t *testing.T) {
	matches := &memoryMatches{}
	h := NewWithServices(&memoryAccounts{password: "test"}, matches, nil)
	token := loginPlayer(t, h)
	const queue = `{"map_id":"island"}`
	if got := requestJSON(t, h, "GET", "rooms", "", "", 200); got["queued_players"] != float64(3) {
		t.Fatalf("rooms: %v", got)
	}
	requestJSON(t, h, "POST", "matchmaking/enqueue", token, queue, 200)
	if got := requestJSON(t, h, "GET", "matchmaking/ticket", token, "", 200); got["map_id"] != "island" {
		t.Fatalf("ticket: %v", got)
	}
	if got := requestJSON(t, h, "POST", "matchmaking/cancel", token, "", 200); got["status"] != "cancelled" {
		t.Fatalf("cancel: %v", got)
	}
	for _, tc := range []struct {
		err     error
		code    int
		message string
	}{
		{matchmaker.ErrInvalid, 400, "invalid match data"},
		{matchmaker.ErrUnauthorized, 401, "invalid room credentials"},
		{matchmaker.ErrConflict, 409, "room state conflict"},
		{matchmaker.ErrUnavailable, 503, "room startup failed"},
		{errors.New("private details"), 500, "platform operation failed"},
	} {
		// 加一层上下文，检查接口仍能识别原始错误，并且不会把内部细节发给玩家。
		matches.err = fmt.Errorf("enqueue: %w", tc.err)
		requestError(t, h, "POST", "matchmaking/enqueue", token, queue, tc.code, tc.message)
	}
	// 核销优先用请求头的房间凭证，旧房间也可以在战报正文中发送凭证和 players 字段。
	const redeem = `{"match_id":"game","report_token":"wrong","connect_token":"entry"}`
	requestJSON(t, h, "POST", "matchmaking/redeem", "room", redeem, 200)
	const report = `{"match_id":"game","report_token":"room","players":[{"user_id":27}]}`
	requestJSON(t, h, "POST", "match/report", "", report, 200)
	if r := matches.report; r.MatchID != "game" || len(r.Players) != 1 || r.Players[0].UserID != 27 {
		t.Fatalf("report: %+v", r)
	}
}
