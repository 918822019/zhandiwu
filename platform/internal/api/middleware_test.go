package api

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"testing"
	"time"

	"platform_srv/internal/matchmaker"
)

// 用内存里的请求和响应检查真正发出的头和字节，不监听端口。
func fetch(h http.Handler, path, encoding string) *httptest.ResponseRecorder {
	r := httptest.NewRequest("GET", "/api/v1/"+path, nil)
	if encoding != "" {
		r.Header.Set("Accept-Encoding", encoding)
	}
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	return w
}

func uncompressed(t *testing.T, w *httptest.ResponseRecorder, compressed bool) []byte {
	t.Helper()
	h := w.Result().Header
	if w.Code != 200 || !strings.Contains(strings.Join(h.Values("Vary"), ","), "Accept-Encoding") ||
		h.Get("X-Content-Type-Options") != "nosniff" || h.Get("X-Request-Id") == "" {
		t.Fatalf("unexpected response %d %v", w.Code, h)
	}
	if !compressed {
		if h.Get("Content-Encoding") != "" {
			t.Fatalf("unexpected compression: %v", h)
		}
		return w.Body.Bytes()
	}
	if h.Get("Content-Encoding") != "gzip" {
		t.Fatalf("missing gzip: %v", h)
	}
	reader, err := gzip.NewReader(w.Body)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	data, err := io.ReadAll(reader)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

func TestGzipNegotiation(t *testing.T) {
	// 内置清单含四条完整记录。单条假记录只有 496 字节，达不到压缩门槛。
	h := NewWithServices(nil, nil, nil)
	plain := uncompressed(t, fetch(h, "catalog/weapons", ""), false)
	if len(plain) < 512 || !json.Valid(plain) {
		t.Fatalf("unexpected fixture size: %d", len(plain))
	}
	for _, tc := range []struct {
		encoding string
		gzip     bool
	}{
		{"gzip", true}, {"br, GZip; q=0.5", true}, {"*", true},
		{"br", false}, {"xgzip", false}, {"gzip;q=0", false},
		{"*;q=1, gzip;q=0.000", false}, {"gzip;q=oops", false},
	} {
		w := fetch(h, "catalog/weapons", tc.encoding)
		if got := uncompressed(t, w, tc.gzip); !bytes.Equal(plain, got) {
			t.Errorf("%q changed catalog", tc.encoding)
		}
	}
	uncompressed(t, fetch(h, "health", "gzip"), false)

	// 正文分两次写入，每次均不到门槛，要以完整长度决定是否压缩。
	for _, size := range []int{511, 512, 513} {
		data := strings.Repeat("a", size)
		handler := (&API{}).middleware(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
			_, _ = io.WriteString(w, data[:256])
			_, _ = io.WriteString(w, data[256:])
		}), Options{})
		if got := uncompressed(t, fetch(handler, "data", "gzip"), size >= 512); string(got) != data {
			t.Fatalf("wrong body for %d bytes", size)
		}
	}
}

func TestCORSPreflightAndAuth(t *testing.T) {
	const origin = "http://localhost:5173"
	h := NewWithOptions(nil, nil, memoryCatalog{}, Options{CORSOrigin: origin})
	for _, tc := range []struct {
		handler http.Handler
		origin  string
		allowed bool
	}{
		{h, origin, true}, {h, origin + ".example", false},
		{NewWithServices(nil, nil, nil), origin, false},
	} {
		r := httptest.NewRequest("OPTIONS", "/api/v1/loadout", nil)
		r.Header.Set("Origin", tc.origin)
		r.Header.Set("Access-Control-Request-Method", "PUT")
		r.Header.Set("Access-Control-Request-Headers", "authorization,content-type")
		w := httptest.NewRecorder()
		tc.handler.ServeHTTP(w, r)
		headers := w.Result().Header
		if tc.allowed {
			if w.Code != 204 || w.Body.Len() != 0 || headers.Get("Access-Control-Allow-Origin") != origin ||
				!strings.Contains(headers.Get("Access-Control-Allow-Methods"), "PUT") ||
				!strings.Contains(headers.Get("Access-Control-Allow-Headers"), "Authorization") {
				t.Fatalf("unexpected preflight: %d %v", w.Code, headers)
			}
		} else if headers.Get("Access-Control-Allow-Origin") != "" {
			t.Fatalf("allowed origin %q", tc.origin)
		}
	}
	// 网页通过跨域检查后仍要提供有效令牌。
	r := httptest.NewRequest("GET", "/api/v1/loadout", nil)
	r.Header.Set("Origin", origin)
	w := httptest.NewRecorder()
	h.ServeHTTP(w, r)
	if w.Code != 401 || w.Header().Get("Access-Control-Allow-Origin") != origin ||
		!strings.Contains(w.Header().Get("Access-Control-Expose-Headers"), "X-Request-Id") {
		t.Fatalf("CORS auth response: %d %v", w.Code, w.Header())
	}
}

// 旧服务只实现 Rooms，新服务直接返回统计快照。两者都能用原来的构造函数。
type measuredMatches struct{ memoryMatches }

func (*measuredMatches) Stats() matchmaker.Stats {
	return matchmaker.Stats{QueuedPlayers: 4, ActiveRooms: 2, MatchesStarted: 7, MatchesFinished: 5, MatchesFailed: 1}
}

func TestInjectedMetrics(t *testing.T) {
	h := NewWithServices(&memoryAccounts{password: "test"}, &measuredMatches{}, memoryCatalog{})
	token := loginPlayer(t, h)
	got := requestJSON(t, h, "GET", "metrics", "", "", 200)
	for key, want := range map[string]float64{
		"requests_total": 2, "requests_in_flight": 1, "active_sessions": 1, "rate_limited_total": 0,
		"queued_players": 4, "active_rooms": 2, "matches_started": 7, "matches_finished": 5, "matches_failed": 1,
	} {
		if got[key] != want {
			t.Fatalf("%s: got %v, want %v", key, got[key], want)
		}
	}
	if len(got) != 12 || got["uptime_sec"].(float64) < 0 || got["goroutines"].(float64) < 1 || got["heap_alloc_mb"].(float64) <= 0 {
		t.Fatal(got)
	}
	requestJSON(t, h, "POST", "auth/logout", token, "", 200)
	if requestJSON(t, h, "GET", "metrics", "", "", 200)["active_sessions"] != float64(0) {
		t.Fatal("logout left an active session")
	}
	old := NewWithServices(nil, &memoryMatches{}, nil)
	got = requestJSON(t, old, "GET", "metrics", "", "", 200)
	if got["queued_players"] != float64(3) || got["active_rooms"] != float64(1) || got["requests_total"] != float64(1) {
		t.Fatalf("old service or shared counters: %v", got)
	}
	now := time.Now()
	a := &API{sessions: map[string]session{"expired": {id: 1, expires: now.Add(-time.Second)}, "ok": {id: 2, expires: now.Add(time.Hour)}}, nextSweep: now.Add(time.Minute)}
	if a.activeSessions() != 1 {
		t.Fatal("expired session counted before next scheduled cleanup")
	}
}

func TestConcurrentRequestsAndRecovery(t *testing.T) {
	// 挡住一次请求，确认另一个请求能看到它。模拟已经写了半份数据才发生的异常。
	var logs bytes.Buffer
	old := log.Writer()
	log.SetOutput(&logs)
	defer log.SetOutput(old)
	const origin = "https://example.test"
	a := &API{started: time.Now()}
	started, release := make(chan struct{}), make(chan struct{})
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/metrics", a.metrics)
	mux.HandleFunc("GET /api/v1/slow", func(w http.ResponseWriter, _ *http.Request) {
		w.Header().Set("Content-Encoding", "gzip")
		w.WriteHeader(201)
		_, _ = io.WriteString(w, "partial-secret")
		close(started)
		<-release
		panic("panic-secret")
	})
	h := a.middleware(mux, Options{CORSOrigin: origin})
	r := httptest.NewRequest("GET", "/api/v1/slow?session_token=query-secret", nil)
	r.Header.Set("Origin", origin)
	w := httptest.NewRecorder()
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		h.ServeHTTP(w, r)
	}()
	<-started
	inFlight := fetch(h, "metrics", "")
	time.Sleep(205 * time.Millisecond)
	close(release)
	wg.Wait()
	if !strings.Contains(inFlight.Body.String(), `"requests_in_flight":2`) {
		t.Fatal(inFlight.Body)
	}
	id := w.Header().Get("X-Request-Id")
	if w.Code != 500 || strings.TrimSpace(w.Body.String()) != `{"error":"platform operation failed"}` ||
		w.Header().Get("Content-Encoding") != "" || w.Header().Get("Access-Control-Allow-Origin") != origin ||
		id == "" || id == inFlight.Header().Get("X-Request-Id") {
		t.Fatalf("invalid recovery: %d %v %s", w.Code, w.Header(), w.Body)
	}
	for _, part := range []string{"request_id=" + id, "stack=", "slow HTTP request", "status=500", "duration_ms="} {
		if !strings.Contains(logs.String(), part) || strings.Contains(logs.String(), "secret") {
			t.Fatalf("missing %q or leaked input: %s", part, logs.String())
		}
	}
	got := requestJSON(t, h, "GET", "metrics", "", "", 200)
	if got["requests_total"] != float64(3) || got["requests_in_flight"] != float64(1) {
		t.Fatalf("counters after panic: %v", got)
	}
}
