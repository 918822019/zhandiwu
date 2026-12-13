// 文件导读：大厅 HTTP 接口的内存级令牌桶限流器（按来源 IP 独立计数）
// 小白理解：防止单个客户端在登录或排队接口疯狂刷请求拖垮大厅。每个 IP 默认
// 允许突发 120 次请求，随后按每秒 2 次的速率自动恢复额度，超限时返回 HTTP 429。
package api

import (
	"net"
	"net/http"
	"sync"
	"time"
)

const (
	burst      = 120   // 单个 IP 的最大令牌容量（满桶允许突发请求数）
	maxBuckets = 16384 // 最多同时跟踪的来源 IP 数量，防止内存被恶意伪造 IP 撑爆
)

// 每个来源 IP 对应一个令牌桶：每次请求扣 1 个令牌，随时间推移按每分钟补满 burst（即每秒 2 个）补充。
type bucket struct {
	tokens float64
	last   time.Time
}

// 线程安全的 IP 令牌桶表，附带每分钟一次的过期清理时间戳。
type limiter struct {
	mu        sync.Mutex
	buckets   map[string]bucket
	nextSweep time.Time
}

// 判断指定 IP 在当前时刻是否允许放行；允许时扣减 1 个令牌并返回 true。
func (l *limiter) allow(ip string, now time.Time) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	if !now.Before(l.nextSweep) {
		// 空闲超过一分钟的桶已经自然补满，直接删掉即可释放内存，不影响下次突发额度。
		for key, b := range l.buckets {
			if now.Sub(b.last) >= time.Minute {
				delete(l.buckets, key)
			}
		}
		l.nextSweep = now.Add(time.Minute)
	}
	b, found := l.buckets[ip]
	if !found {
		if len(l.buckets) >= maxBuckets {
			return false
		}
		b = bucket{tokens: burst, last: now}
	} else if now.After(b.last) {
		b.tokens = min(burst, b.tokens+now.Sub(b.last).Minutes()*burst)
		b.last = now
	}
	ok := b.tokens >= 1
	if ok {
		b.tokens--
	}
	l.buckets[ip] = b
	return ok
}

// 中间件包装器：每条路由各自拥有独立的限流器（登录后仍可立刻排队）。
// 仅采信底层 TCP 连接的真实远端 IP，不信任客户端可伪造的 X-Forwarded-For 请求头。
func (a *API) limit(next http.HandlerFunc) http.HandlerFunc {
	l := &limiter{buckets: make(map[string]bucket)}
	return func(w http.ResponseWriter, r *http.Request) {
		ip, _, err := net.SplitHostPort(r.RemoteAddr)
		if err != nil {
			ip = r.RemoteAddr
		}
		if !l.allow(ip, time.Now()) {
			// 只统计真正被令牌桶拦下的请求，供 /api/v1/metrics 运维指标展示。
			a.rateLimited.Add(1)
			w.Header().Set("Retry-After", "1")
			fail(w, http.StatusTooManyRequests, "too many requests")
			return
		}
		next(w, r)
	}
}
