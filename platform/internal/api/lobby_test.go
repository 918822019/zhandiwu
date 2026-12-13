package api

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
	"platform_srv/internal/spawner"
)

// 每个用例使用一份临时库。只有验收脚本启动真正的房间进程，单元测试只需检查接口和队列。
func testLobby(t *testing.T) (http.Handler, *db.DB) {
	t.Helper()
	d, err := db.Open(filepath.Join(t.TempDir(), "lobby.db"))
	if err != nil {
		t.Fatal(err)
	}
	m := matchmaker.New(d, spawner.Config{}, 27100, 27100)
	t.Cleanup(func() { m.Close(); _ = d.Close() })
	return New(d, m), d
}

func register(t *testing.T, h http.Handler, name string) string {
	t.Helper()
	result := requestJSON(t, h, "POST", "auth/login", "", fmt.Sprintf(`{"username":%q,"password":"old"}`, name), 200)
	return result["session_token"].(string)
}

func TestPasswordAndLogout(t *testing.T) {
	h, _ := testLobby(t)
	first := register(t, h, "海风")
	other := register(t, h, "海风")
	anotherUser := register(t, h, "星光")
	requestJSON(t, h, "GET", "auth/me", "", "", 401)
	me := requestJSON(t, h, "GET", "auth/me", first, "", 200)
	if me["username"] != "海风" || me["created_at"] == nil || me["loadout"] == nil || me["password_hash"] != nil || me["session_token"] != nil {
		t.Fatal(me)
	}
	requestJSON(t, h, "POST", "auth/password", first, `{"old_password":"wrong","new_password":"new"}`, 401)
	requestJSON(t, h, "POST", "auth/password", first, `{"old_password":"old","new_password":""}`, 400)
	requestJSON(t, h, "GET", "auth/me", other, "", 200)
	requestJSON(t, h, "POST", "auth/password", first, `{"old_password":"old","new_password":"new"}`, 200)
	requestJSON(t, h, "GET", "auth/me", other, "", 401)
	requestJSON(t, h, "GET", "auth/me", first, "", 200)
	requestJSON(t, h, "POST", "auth/login", "", `{"username":"海风","password":"old"}`, 401)
	requestJSON(t, h, "POST", "auth/login", "", `{"username":"海风","password":"new"}`, 200)
	res := requestJSON(t, h, "POST", "auth/password", first, `{"old_password":"new","new_password":"next","refresh_session":true}`, 200)
	next := res["session_token"].(string)
	if next == "" || next == first {
		t.Fatal("missing session rotation")
	}
	requestJSON(t, h, "GET", "auth/me", first, "", 401)
	requestJSON(t, h, "GET", "auth/me", next, "", 200)
	requestJSON(t, h, "POST", "auth/logout", "", fmt.Sprintf(`{"session_token":%q}`, next), 200)
	requestJSON(t, h, "GET", "auth/me", next, "", 401)
	requestJSON(t, h, "POST", "auth/logout", next, "", 401)
	requestJSON(t, h, "GET", "auth/me", anotherUser, "", 200)
	requestJSON(t, h, "POST", "auth/logout", anotherUser, "", 200)
	requestJSON(t, h, "GET", "loadout", anotherUser, "", 401)
}

func TestPartyRoutesAndChunkedCancel(t *testing.T) {
	h, _ := testLobby(t)
	first, second := register(t, h, "甲"), register(t, h, "乙")
	for _, path := range []string{"party/create", "party/leave", "matchmaking/leave"} {
		requestJSON(t, h, "POST", path, "", "", 401)
	}
	requestJSON(t, h, "GET", "party", "", "", 401)
	requestJSON(t, h, "POST", "party/create", first, `{"mode_id":"no"}`, 400)
	p := requestJSON(t, h, "POST", "party/create", first, "", 200)
	requestJSON(t, h, "POST", "party/create", first, "", 409)
	requestJSON(t, h, "POST", "party/join", second, `{"party_id":"no"}`, 404)
	invitation := fmt.Sprintf(`{"party_id":%q}`, p["party_id"])
	joined := requestJSON(t, h, "POST", "party/join", second, invitation, 200)
	if len(joined["members"].([]any)) != 2 || joined["party_id"] != p["party_id"] {
		t.Fatal(joined)
	}
	me := requestJSON(t, h, "GET", "auth/me", first, "", 200)
	if me["party"].(map[string]any)["party_id"] != p["party_id"] {
		t.Fatal(me)
	}
	requestJSON(t, h, "POST", "matchmaking/enqueue", first, `{"mode_id":"missing"}`, 400)
	requestJSON(t, h, "POST", "matchmaking/enqueue", first, `{}`, 200)
	requestJSON(t, h, "POST", "matchmaking/leave", first, "", 409)
	// 分块传输没有预先声明的长度。空正文允许使用请求头登录，半个 JSON 仍是错误请求。
	for _, tc := range []struct {
		body string
		code int
	}{{"{", 400}, {"", 200}} {
		r := httptest.NewRequest("POST", "/api/v1/matchmaking/cancel", strings.NewReader(tc.body))
		r.ContentLength = -1
		r.TransferEncoding = []string{"chunked"}
		r.Header.Set("X-Session-Token", first)
		w := httptest.NewRecorder()
		h.ServeHTTP(w, r)
		if w.Code != tc.code || tc.code == 200 && !strings.Contains(w.Body.String(), "cancelled") {
			t.Fatal(w.Code, w.Body)
		}
	}
	requestJSON(t, h, "POST", "matchmaking/leave", first, "", 200)
	requestJSON(t, h, "POST", "party/leave", first, "", 200)
	if got := requestJSON(t, h, "GET", "party", second, "", 200); got["leader_id"] == p["leader_id"] {
		t.Fatal(got)
	}
	requestJSON(t, h, "POST", "party/leave", second, "", 200)
	requestJSON(t, h, "POST", "party/join", first, invitation, 404)
}

func TestPublicStatsAndEquipment(t *testing.T) {
	h, d := testLobby(t)
	for _, name := range []string{"gadgets", "perks"} {
		got := getCatalog(t, h, name)
		if len(got[name].([]any)) != 4 || got["format"] == nil {
			t.Fatal(got)
		}
	}
	token := register(t, h, "小明")
	me := requestJSON(t, h, "GET", "auth/me", token, "", 200)
	id := int64(me["user_id"].(float64))
	requestJSON(t, h, "PUT", "loadout", token, `{"gadget_id":3,"perk_flags":15}`, 200)
	requestJSON(t, h, "PUT", "loadout", token, `{"gadget_id":4}`, 400)
	requestJSON(t, h, "PUT", "loadout", token, `{"perk_flags":16}`, 400)
	if err := d.SaveReport(db.Report{MatchID: "final", MapName: "map", ModeID: "duo", WinnerTeam: 2,
		Players: []db.PlayerStats{{UserID: id, Kills: 3, Deaths: 2, Headshots: 1, Captures: 4, BuildingsBroken: 5}}}); err != nil {
		t.Fatal(err)
	}
	for _, sort := range []string{"kills", "wins", "captures", "kd", "headshots", "buildings"} {
		list := requestJSON(t, h, "GET", "leaderboard?sort="+sort+"&limit=1", "", "", 200)
		row := list["players"].([]any)[0].(map[string]any)
		if row["rank"] != float64(1) || row["kd"] != 1.5 || row["wins"] != float64(0) || row["username"] != "小明" {
			t.Fatal(row)
		}
	}
	for _, path := range []string{"profile/bad", "leaderboard?sort=unknown", "leaderboard?limit=oops"} {
		requestJSON(t, h, "GET", path, "", "", 400)
	}
	for _, path := range []string{"rooms/missing", "matches/missing", "profile/999"} {
		requestJSON(t, h, "GET", path, "", "", 404)
	}
	detail := requestJSON(t, h, "GET", "matches/final", "", "", 200)
	profile := requestJSON(t, h, "GET", fmt.Sprintf("profile/%d", id), "", "", 200)
	if detail["mode_id"] != "duo" || detail["players"].([]any)[0].(map[string]any)["username"] != "小明" ||
		profile["career"].(map[string]any)["kills"] != float64(3) {
		t.Fatal(detail, profile)
	}
	data, _ := json.Marshal([]any{detail, profile})
	for _, secret := range []string{"password_hash", "session_token", "loadout", "connect_token", "party_id"} {
		if strings.Contains(string(data), secret) {
			t.Fatalf("public response exposes %s", secret)
		}
	}
}

func TestBucketRefillAndLimits(t *testing.T) {
	// 用指定的时间检查半秒补一个令牌，不让测试真的等待一分钟。
	now := time.Unix(1234, 0)
	l := limiter{buckets: make(map[string]bucket)}
	for range burst {
		if !l.allow("a", now) {
			t.Fatal("burst cut short")
		}
	}
	if l.allow("a", now) || !l.allow("b", now) || !l.allow("a", now.Add(500*time.Millisecond)) || l.allow("a", now.Add(500*time.Millisecond)) {
		t.Fatal("incorrect refill")
	}
	l.allow("other", now.Add(2*time.Minute))
	if len(l.buckets) != 1 {
		t.Fatal("stale buckets retained")
	}
	// 使用故意缺参数的请求，验证限流先于登录和入队逻辑，两条路由互不消耗额度。
	h := NewWithServices(&memoryAccounts{}, &memoryMatches{}, nil)
	for _, path := range []string{"auth/login", "matchmaking/enqueue"} {
		for i := 0; i < burst*2; i++ {
			r := httptest.NewRequest("POST", "/api/v1/"+path, strings.NewReader("{}"))
			r.RemoteAddr = fmt.Sprintf("127.0.0.1:%d", 1000+i)
			w := httptest.NewRecorder()
			h.ServeHTTP(w, r)
			if w.Code == 429 {
				if i < burst || w.Header().Get("Retry-After") == "" {
					t.Fatal("unexpected rate limit")
				}
				break
			}
			if i == burst*2-1 {
				t.Fatalf("%s is not limited", path)
			}
		}
	}
	// 两个独立的桶各拒绝一次。普通的 400 和 401 不能增加限流计数。
	got := requestJSON(t, h, "GET", "metrics", "", "", 200)
	if got["rate_limited_total"] != float64(2) {
		t.Fatalf("unexpected rate limit count: %v", got)
	}
}
