// 本文件检查五模块架构中模块 1 的 HTTP 入口和会话表。
// 用过期时间模拟玩家离线，再用内存里的请求检查大厅收到的状态码、响应头和 JSON。
// 全程无需监听端口或启动房间，真实进程之间的交互由 tests/test_platform_m1.py 验证。
package api

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"reflect"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
	"platform_srv/internal/spawner"
)

// 和目录包共用测试清单，不依赖机器上是否已有烘焙好的内容。
const fixtureDir = "../catalog/testdata"

func testCatalog(t *testing.T) *catalog.Catalog {
	t.Helper()
	cat, err := catalog.LoadDir(fixtureDir)
	if err != nil {
		t.Fatal(err)
	}
	return cat
}

// 不带会话令牌请求目录，同时核对主菜单需要的响应头和只读限制。
func getCatalog(t *testing.T, handler http.Handler, name string) map[string]any {
	t.Helper()
	path := "/api/v1/catalog/" + name
	w := httptest.NewRecorder()
	handler.ServeHTTP(w, httptest.NewRequest("GET", path, nil))
	if w.Code != 200 || w.Header().Get("Content-Type") != "application/json; charset=utf-8" || w.Header().Get("Cache-Control") != "no-store" {
		t.Fatalf("%s: got %d %v", path, w.Code, w.Header())
	}
	var body map[string]any
	if err := json.Unmarshal(w.Body.Bytes(), &body); err != nil {
		t.Fatal(err)
	}
	w = httptest.NewRecorder()
	handler.ServeHTTP(w, httptest.NewRequest("PUT", path, nil))
	if w.Code != 405 {
		t.Fatalf("PUT %s: got %d, want 405", path, w.Code)
	}
	return body
}

func TestCatalogRoutes(t *testing.T) {
	// 旧调用方只传匹配管理器也能看到已加载的目录。没有管理器时则使用内置目录。
	m := matchmaker.NewWithCatalog(nil, spawner.Config{}, 27100, 27100, testCatalog(t))
	defer m.Close()
	loaded, fallback := New(nil, m), New(nil, nil)
	for _, tc := range []struct {
		name, file   string
		builtInCount int
	}{
		{"weapons", "weapons_catalog.json", 4},
		{"maps", "maps_manifest.json", 1},
		{"modes", "modes_catalog.json", 0},
		{"factions", "factions_catalog.json", 0},
	} {
		t.Run(tc.name, func(t *testing.T) {
			data, err := os.ReadFile(filepath.Join(fixtureDir, tc.file))
			if err != nil {
				t.Fatal(err)
			}
			var want map[string]any
			if err := json.Unmarshal(data, &want); err != nil {
				t.Fatal(err)
			}
			// 逐字段核对，连地图的相对路径也必须原样保留。武器包文件名只供服务器使用。
			delete(want, "binary_file")
			if got := getCatalog(t, loaded, tc.name); !reflect.DeepEqual(got, want) {
				t.Fatalf("%s response differs from %s: %v", tc.name, tc.file, got)
			}
			got := getCatalog(t, fallback, tc.name)
			rows, ok := got[tc.name].([]any)
			if got["format"] != want["format"] || !ok || len(rows) != tc.builtInCount {
				t.Fatalf("unexpected built-in %s: %v", tc.name, got)
			}
		})
	}
}

func TestLoadoutUsesCatalog(t *testing.T) {
	d, err := db.Open(filepath.Join(t.TempDir(), "loadout.sqlite3"))
	if err != nil {
		t.Fatal(err)
	}
	defer d.Close()
	for _, tc := range []struct {
		name   string
		cat    *catalog.Catalog
		lastID int
	}{
		{"built-in", nil, 3},
		{"loaded", testCatalog(t), 4},
	} {
		t.Run(tc.name, func(t *testing.T) {
			handler := NewWithCatalog(d, nil, tc.cat)
			w := httptest.NewRecorder()
			handler.ServeHTTP(w, httptest.NewRequest("POST", "/api/v1/auth/login",
				strings.NewReader(`{"username":"player","password":"test"}`)))
			var login struct {
				ID    int64  `json:"user_id"`
				Token string `json:"session_token"`
			}
			if err := json.Unmarshal(w.Body.Bytes(), &login); err != nil || w.Code != 200 || login.Token == "" {
				t.Fatalf("login failed: %d %v", w.Code, err)
			}
			// 先保存目录里的最后一把武器，再尝试超出范围的编号。失败的请求不能覆盖已保存的配装。
			for _, id := range []int{tc.lastID, tc.lastID + 1, -1} {
				r := httptest.NewRequest("PUT", "/api/v1/loadout", strings.NewReader(`{"primary_weapon_id":`+strconv.Itoa(id)+`}`))
				r.Header.Set("Authorization", "Bearer "+login.Token)
				w = httptest.NewRecorder()
				handler.ServeHTTP(w, r)
				if id == tc.lastID {
					if w.Code != 200 {
						t.Fatalf("weapon %d: %d %s", id, w.Code, w.Body)
					}
				} else if w.Code != 400 || strings.TrimSpace(w.Body.String()) != `{"error":"invalid loadout"}` {
					t.Fatalf("invalid weapon %d: %d %s", id, w.Code, w.Body)
				}
			}
			if l, err := d.Loadout(login.ID); err != nil || l.PrimaryWeaponID != int64(tc.lastID) {
				t.Fatalf("stored loadout: %+v %v", l, err)
			}
		})
	}
}

func TestSessionCleanup(t *testing.T) {
	// 直接放入一条已经过期的记录，避免让测试真的等 24 小时。两名玩家互相不会使用对方的令牌。
	now := time.Now()
	expired := session{id: 1, expires: now.Add(-time.Hour)}
	a := &API{sessions: map[string]session{
		"forgotten": expired,
		"active":    {id: 2, expires: now.Add(time.Hour)},
	}}
	a.storeSession("new", 3)
	if _, found := a.sessions["forgotten"]; found {
		t.Fatal("login left an abandoned session in the table")
	}
	if s := a.sessions["new"]; s.id != 3 || s.expires.Before(now.Add(24*time.Hour)) || s.expires.After(time.Now().Add(24*time.Hour)) {
		t.Fatalf("unexpected new session: %+v", s)
	}

	// 模拟刚清理完就有两份凭证过期。查验其中一份要立即拒绝，同时不应反复扫描全表。
	a.sessions["stale"] = expired
	a.sessions["unused"] = expired
	if _, ok := a.sessionID("stale"); ok {
		t.Fatal("accepted an expired token between sweeps")
	}
	if _, found := a.sessions["stale"]; found {
		t.Fatal("did not remove the expired token on access")
	}
	if _, found := a.sessions["unused"]; !found {
		t.Fatal("swept the whole table again before the next sweep")
	}

	// 即使没有新玩家登录，到下一轮清理时，老玩家查票也能带走未使用的过期凭证。
	a.nextSweep = now
	if id, ok := a.sessionID("active"); !ok || id != 2 {
		t.Fatal("lost a valid session during cleanup")
	}
	if _, found := a.sessions["unused"]; found || len(a.sessions) != 2 {
		t.Fatalf("unexpected sessions after lookup: %v", a.sessions)
	}
}

func TestConcurrentSessions(t *testing.T) {
	// 让多位玩家同时登录、查票，第一位拿到锁的人还会顺手清理旧会话。
	a := &API{sessions: map[string]session{"old": {id: 99, expires: time.Now().Add(-time.Hour)}}}
	const users = 32
	var wg sync.WaitGroup
	for i := range users {
		wg.Add(1)
		go func() {
			defer wg.Done()
			token := strconv.Itoa(i)
			a.storeSession(token, int64(i+1))
			if id, ok := a.sessionID(token); !ok || id != int64(i+1) {
				t.Errorf("session %s has account %d, valid=%t", token, id, ok)
			}
		}()
	}
	// 等所有任务结束再直接数表中的记录，避免测试本身与正在写表的任务发生冲突。
	wg.Wait()
	if len(a.sessions) != users {
		t.Fatalf("got %d sessions, want %d", len(a.sessions), users)
	}
}

func TestSessionTokenPriority(t *testing.T) {
	// 给不同来源的凭证分配不同账号，就能看出接口实际采用哪一个。
	a := &API{sessions: make(map[string]session)}
	for i, token := range []string{"bearer", "header", "body", "query"} {
		a.storeSession(token, int64(i+1))
	}
	for _, tc := range []struct {
		authorization, header, body string
		want                        int64
	}{
		{"bEaReR bearer", "header", "body", 1},
		{"", "header", "body", 2},
		{"", "", "body", 3},
		{"", "", "", 4},
	} {
		r := httptest.NewRequest("PUT", "/api/v1/loadout?session_token=query", nil)
		r.Header.Set("Authorization", tc.authorization)
		r.Header.Set("X-Session-Token", tc.header)
		if id, ok := a.auth(httptest.NewRecorder(), r, tc.body); !ok || id != tc.want {
			t.Fatalf("got account %d, valid=%t, want account %d", id, ok, tc.want)
		}
	}
	// 取消排队不从网址取令牌，即使网址中的令牌有效也不能让请求通过。
	w := httptest.NewRecorder()
	a.cancel(w, httptest.NewRequest("POST", "/api/v1/matchmaking/cancel?session_token=query", nil))
	if w.Code != 401 {
		t.Fatalf("cancel with query token returned %d", w.Code)
	}
}

func TestHTTPContract(t *testing.T) {
	// 这些用例只读空队列，或在访问数据库之前就被拦下。无需为每条路由准备真实账号。
	m := matchmaker.New(nil, spawner.Config{}, 27100, 27100)
	defer m.Close()
	handler := New(nil, m)
	const invalidSession = `{"error":"invalid or expired session"}`
	const invalidRoom = `{"error":"invalid room credentials"}`
	for _, tc := range []struct {
		method, path, body string
		status             int
		want               string
	}{
		{"GET", "health", "", 200, `{"status":"ok"}`},
		{"POST", "auth/login", "{}", 400, `{"error":"invalid username or password"}`},
		{"POST", "auth/login", "{} {}", 400, `{"error":"unexpected JSON data"}`},
		{"GET", "loadout", "", 401, invalidSession},
		{"PUT", "loadout", "{}", 401, invalidSession},
		{"GET", "profile/history", "", 401, invalidSession},
		{"GET", "rooms", "", 200, `{"queued_players":0,"active_rooms":[]}`},
		{"POST", "matchmaking/enqueue", "{}", 401, invalidSession},
		{"POST", "matchmaking/cancel", "", 401, invalidSession},
		{"GET", "matchmaking/ticket", "", 401, invalidSession},
		{"POST", "matchmaking/redeem", "{}", 401, invalidRoom},
		{"POST", "match/report", "{}", 401, invalidRoom},
	} {
		t.Run(tc.method+" "+tc.path, func(t *testing.T) {
			// Recorder 替客户端收下响应，连错误返回的字段名和禁止缓存的响应头也一起检查。
			w := httptest.NewRecorder()
			r := httptest.NewRequest(tc.method, "/api/v1/"+tc.path, strings.NewReader(tc.body))
			handler.ServeHTTP(w, r)
			if w.Code != tc.status || strings.TrimSpace(w.Body.String()) != tc.want {
				t.Fatalf("got %d %s, want %d %s", w.Code, w.Body.String(), tc.status, tc.want)
			}
			if w.Header().Get("Content-Type") != "application/json; charset=utf-8" || w.Header().Get("Cache-Control") != "no-store" {
				t.Errorf("unexpected headers: %v", w.Header())
			}
		})
	}
}
