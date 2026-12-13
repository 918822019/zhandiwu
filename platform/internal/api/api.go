// Package api 把大厅和房间发来的 HTTP 请求交给相应的 Go 函数处理。
// 在五模块架构中，这里是模块 1（平台服务）的入口，局内的 UDP 数据直接在玩家和房间之间传送。
// 读代码可以从 NewWithOptions 的路由表开始，跟着登录、核对令牌、读写数据库或匹配队列，最后看 write 如何返回 JSON。
package api

import (
	"bytes"
	"encoding/json"
	"io"
	"log"
	"net/http"
	"runtime"
	"runtime/metrics"
	"sync"
	"sync/atomic"
	"time"

	"platform_srv/internal/catalog"
	"platform_srv/internal/matchmaker"
)

// API 把请求交给对应的服务。登录会话只保存在当前大厅进程里。
type API struct {
	accounts AccountStore
	matches  MatchService
	catalog  CatalogReader
	// 每个大厅独立计数。原子加法让不同请求能同时更新指标，无需占用会话锁。
	started     time.Time
	requests    atomic.Uint64
	inFlight    atomic.Int64
	rateLimited atomic.Uint64
	// 登录从验密到发令牌为一次读操作。改密独占这把锁，避免旧密码校验通过后再补发旧会话。
	credentials sync.RWMutex

	// net/http 会同时处理多个请求。sync.Mutex 互斥锁让同一时刻只有一个请求能操作会话表和清理时间。
	mu          sync.Mutex
	sessions    map[string]session
	nextSweep   time.Time
	firstExpiry time.Time
}

// NewWithServices 接收账号、匹配和目录服务，注册所有路由。
// 优先用调用方指定的目录，其次用匹配服务的目录。两者都没有时才使用内置目录。
func NewWithServices(accounts AccountStore, matches MatchService, cat CatalogReader) http.Handler {
	return NewWithOptions(accounts, matches, cat, Options{})
}

// Options 的零值保持原有行为。只有指定浏览器页面的来源时才启用跨域调试。
type Options struct {
	CORSOrigin string
}

// NewWithOptions 让命令行和内存测试使用同一套路由及中间件。
func NewWithOptions(accounts AccountStore, matches MatchService, cat CatalogReader, opts Options) http.Handler {
	if cat == nil && matches != nil {
		if shared := matches.Catalog(); shared != nil {
			cat = shared
		}
	}
	if cat == nil {
		cat = catalog.Default()
	}
	a := &API{accounts: accounts, matches: matches, catalog: cat, sessions: make(map[string]session), started: time.Now()}
	mux := http.NewServeMux()
	mux.HandleFunc("GET /api/v1/health", publicCatalog(map[string]any{"status": "ok"}))
	mux.HandleFunc("GET /api/v1/metrics", a.metrics)
	// 主菜单在登录前就能读取这些信息。地图保留清单里的相对路径，房间启动用的本机路径不对外发送。
	mux.HandleFunc("GET /api/v1/catalog/weapons", publicCatalog(map[string]any{
		"format": catalog.WeaponsFormat, "crc64": cat.WeaponsCRC64(), "weapons": cat.Weapons(),
	}))
	mux.HandleFunc("GET /api/v1/catalog/maps", publicCatalog(map[string]any{
		"format": catalog.MapsFormat, "default_map_id": cat.DefaultMapID(), "maps": cat.Maps(),
	}))
	mux.HandleFunc("GET /api/v1/catalog/modes", publicCatalog(map[string]any{
		"format": catalog.ModesFormat, "default_mode_id": cat.DefaultModeID(), "modes": cat.Modes(),
	}))
	mux.HandleFunc("GET /api/v1/catalog/factions", publicCatalog(map[string]any{
		"format": catalog.FactionsFormat, "factions": cat.Factions(),
	}))
	mux.HandleFunc("GET /api/v1/catalog/gadgets", publicCatalog(map[string]any{
		"format": catalog.GadgetsFormat, "gadgets": cat.Gadgets(),
	}))
	mux.HandleFunc("GET /api/v1/catalog/perks", publicCatalog(map[string]any{
		"format": catalog.PerksFormat, "perks": cat.Perks(),
	}))
	mux.HandleFunc("POST /api/v1/auth/login", a.limit(a.login))
	mux.HandleFunc("POST /api/v1/auth/logout", a.logout)
	mux.HandleFunc("POST /api/v1/auth/password", a.password)
	mux.HandleFunc("GET /api/v1/auth/me", a.me)
	mux.HandleFunc("GET /api/v1/loadout", a.getLoadout)
	mux.HandleFunc("PUT /api/v1/loadout", a.putLoadout)
	mux.HandleFunc("GET /api/v1/profile/history", a.profileHistory)
	mux.HandleFunc("GET /api/v1/profile/{user_id}", a.publicProfile)
	mux.HandleFunc("GET /api/v1/leaderboard", a.leaderboard)
	mux.HandleFunc("GET /api/v1/matches/{match_id}", a.matchDetail)
	mux.HandleFunc("POST /api/v1/party/create", a.createParty)
	mux.HandleFunc("POST /api/v1/party/join", a.joinParty)
	mux.HandleFunc("POST /api/v1/party/leave", a.leaveParty)
	mux.HandleFunc("GET /api/v1/party", a.party)
	mux.HandleFunc("GET /api/v1/rooms", a.rooms)
	mux.HandleFunc("GET /api/v1/rooms/{match_id}", a.room)
	mux.HandleFunc("POST /api/v1/matchmaking/enqueue", a.limit(a.enqueue))
	mux.HandleFunc("POST /api/v1/matchmaking/cancel", a.cancel)
	mux.HandleFunc("POST /api/v1/matchmaking/leave", a.leave)
	mux.HandleFunc("GET /api/v1/matchmaking/ticket", a.ticket)
	mux.HandleFunc("POST /api/v1/matchmaking/redeem", a.redeem)
	mux.HandleFunc("POST /api/v1/match/report", a.report)
	return a.middleware(mux, opts)
}

// 只读取数量，不把账号、票据或房间密钥带进监控结果。
func (a *API) metrics(w http.ResponseWriter, _ *http.Request) {
	var stats matchmaker.Stats
	if reader, ok := a.matches.(matchStatsReader); ok {
		stats = reader.Stats()
	} else if a.matches != nil {
		// 旧实现没有累计数据，仍可通过已有房间列表计算当前人数和房间数。
		queued, rooms := a.matches.Rooms()
		stats.QueuedPlayers, stats.ActiveRooms = queued, len(rooms)
	}
	// 只向 Go 运行时查询堆中对象占用的字节数，再换算成 MiB。
	samples := []metrics.Sample{{Name: "/memory/classes/heap/objects:bytes"}}
	metrics.Read(samples)
	write(w, http.StatusOK, map[string]any{
		"uptime_sec":         int64(time.Since(a.started) / time.Second),
		"requests_total":     a.requests.Load(),
		"requests_in_flight": a.inFlight.Load(),
		"rate_limited_total": a.rateLimited.Load(),
		"active_sessions":    a.activeSessions(),
		"queued_players":     stats.QueuedPlayers,
		"active_rooms":       stats.ActiveRooms,
		"matches_started":    stats.MatchesStarted,
		"matches_finished":   stats.MatchesFinished,
		"matches_failed":     stats.MatchesFailed,
		"goroutines":         runtime.NumGoroutine(),
		"heap_alloc_mb":      float64(samples[0].Value.Uint64()) / (1 << 20),
	})
}

// 目录在启动时就已确定。原文和压缩版只生成一次，多名玩家打开菜单时可直接共用。
func publicCatalog(body map[string]any) http.HandlerFunc {
	var plain, compressed bytes.Buffer
	if err := json.NewEncoder(&plain).Encode(body); err != nil {
		return func(w http.ResponseWriter, _ *http.Request) { internal(w, err) }
	}
	if plain.Len() >= gzipThreshold {
		if err := compressJSON(&compressed, plain.Bytes()); err != nil {
			return func(w http.ResponseWriter, _ *http.Request) { internal(w, err) }
		}
	}
	return func(w http.ResponseWriter, r *http.Request) {
		jsonHeaders(w)
		data := plain.Bytes()
		if compressed.Len() > 0 && acceptsGzip(r.Header) {
			w.Header().Set("Content-Encoding", "gzip")
			data = compressed.Bytes()
		}
		_, _ = w.Write(data)
	}
}

// no-store 提醒客户端不要缓存令牌、票据或随对局变化的状态。
func jsonHeaders(w http.ResponseWriter) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.Header().Set("Cache-Control", "no-store")
}

// 先设响应头，再写正文。编码失败时交给外层统一丢弃未发送的内容并返回 500。
func write(w http.ResponseWriter, status int, value any) {
	jsonHeaders(w)
	w.WriteHeader(status)
	if err := json.NewEncoder(w).Encode(value); err != nil {
		panic(err)
	}
}

// 统一错误响应的 JSON 字段和 HTTP 状态码，让大厅可以同时判断失败类型并显示提示。
func fail(w http.ResponseWriter, status int, msg string) {
	write(w, status, map[string]string{"error": msg})
}

// 服务器日志保留具体错误，给客户端的 500 响应只提供通用提示，避免泄露内部细节。
func internal(w http.ResponseWriter, err error) {
	log.Printf("platform operation failed: %v", err)
	fail(w, 500, "platform operation failed")
}

// 限制请求体大小，只接受一个完整的 JSON 值。格式错误在这里直接返回 HTTP 400，后面的业务函数不会处理半份数据。
func read(w http.ResponseWriter, r *http.Request, v any) bool {
	return decodeBody(w, r, v, false)
}

// 分块传输时长度可能为 -1。实际读取到结尾才知道正文为空，损坏或超长的正文仍然要拒绝。
func decodeBody(w http.ResponseWriter, r *http.Request, v any, optional bool) bool {
	r.Body = http.MaxBytesReader(w, r.Body, 1<<20)
	dec := json.NewDecoder(r.Body)
	if err := dec.Decode(v); err != nil {
		if optional && err == io.EOF {
			return true
		}
		fail(w, 400, "invalid JSON body")
		return false
	}
	// 第一次 Decode 成功只代表读到了第一个值。再读应当到达 EOF（输入结尾），否则即使前半段合法，这一请求也会被拒绝。
	if err := dec.Decode(new(any)); err != io.EOF {
		fail(w, 400, "unexpected JSON data")
		return false
	}
	return true
}
