// 文件导读：大厅 HTTP 公共中间件（异常恢复、安全响应头、结构化日志、Gzip 压缩与请求计数）
// 小白理解：所有 HTTP 请求在进入具体业务处理器前都会经过这里的统一拦截链路，
// 保证单个请求 panic 不会把整个大厅进程带崩，并自动对较大的 JSON 响应做 Gzip 压缩。
package api

import (
	"compress/gzip"
	"io"
	"log/slog"
	"net/http"
	"runtime/debug"
	"strconv"
	"strings"
	"sync"
	"time"
)

const gzipThreshold = 512

// 一个请求头里可以列出多种压缩方式，也可以有多个同名请求头。
// 明确写了 gzip;q=0 时即使还有通配符，也要按客户端的意愿发送原文。
func acceptsGzip(h http.Header) bool {
	wildcard := false
	for _, line := range h.Values("Accept-Encoding") {
		for line != "" {
			var part string
			part, line, _ = strings.Cut(line, ",")
			name, param, hasParam := strings.Cut(part, ";")
			name = strings.TrimSpace(name)
			if name != "*" && !strings.EqualFold(name, "gzip") {
				continue
			}
			allowed := true
			if hasParam {
				key, value, _ := strings.Cut(param, "=")
				q, err := strconv.ParseFloat(strings.TrimSpace(value), 64)
				allowed = strings.EqualFold(strings.TrimSpace(key), "q") && err == nil && q > 0 && q <= 1
			}
			if name != "*" {
				return allowed
			}
			wildcard = allowed
		}
	}
	return wildcard
}

// 压缩器内部有较大的工作区。用完放回池中，让下一个请求复用，且不再引用上一个连接。
var gzipPool = sync.Pool{New: func() any {
	w, _ := gzip.NewWriterLevel(io.Discard, gzip.BestSpeed)
	return w
}}

func compressJSON(dst io.Writer, data []byte) error {
	gz := gzipPool.Get().(*gzip.Writer)
	gz.Reset(dst)
	_, err := gz.Write(data)
	if closeErr := gz.Close(); err == nil {
		err = closeErr
	}
	gz.Reset(io.Discard)
	gzipPool.Put(gz)
	return err
}

// 大厅的响应是完整的 JSON，不需要流式发送。暂存正文和状态码，既能判断是否达到
// 压缩门槛，也能在处理函数出错时丢弃半份数据，避免让玩家收到错误的成功响应。
type response struct {
	header http.Header
	status int
	body   []byte
}

func (w *response) Header() http.Header { return w.header }

func (w *response) WriteHeader(code int) {
	if w.status == 0 {
		w.status = code
	}
}

func (w *response) Write(p []byte) (int, error) {
	w.WriteHeader(http.StatusOK)
	w.body = append(w.body, p...)
	return len(p), nil
}

var responsePool = sync.Pool{New: func() any { return new(response) }}

// 正文只在处理函数返回后写入网络。已压缩的清单无需再次压缩，HEAD 只返回响应头。
func (w *response) send(dst http.ResponseWriter, r *http.Request) error {
	w.WriteHeader(http.StatusOK)
	compress := len(w.body) >= gzipThreshold && w.header.Get("Content-Encoding") == "" && acceptsGzip(r.Header)
	if compress {
		w.header.Del("Content-Length")
		w.header.Set("Content-Encoding", "gzip")
	}
	dst.WriteHeader(w.status)
	if r.Method == http.MethodHead || len(w.body) == 0 {
		return nil
	}
	if compress {
		return compressJSON(dst, w.body)
	}
	_, err := dst.Write(w.body)
	return err
}

// 浏览器先用 OPTIONS 询问能否跨域访问。只有显式配置的页面能得到许可，
// 不向任意来源回显 Origin，也不让预检占用登录或排队额度。
func setCORS(h http.Header, r *http.Request, origin string, preflight bool) {
	if origin == "" {
		return
	}
	h.Add("Vary", "Origin")
	if r.Header.Get("Origin") != origin {
		return
	}
	h.Set("Access-Control-Allow-Origin", origin)
	h.Set("Access-Control-Expose-Headers", "X-Request-Id, Retry-After")
	if preflight {
		h.Set("Access-Control-Allow-Methods", "GET, HEAD, POST, PUT, OPTIONS")
		h.Set("Access-Control-Allow-Headers", "Authorization, Content-Type, X-Session-Token, X-Request-Id")
	}
}

// 只记录路由模板和调用栈。网址参数、请求正文和 panic 的具体内容都可能含有凭证。
func serveSafely(w *response, r *http.Request, next http.Handler, id string) {
	defer func() {
		if recover() != nil {
			slog.Error("HTTP handler panic", "request_id", id, "route", r.Pattern, "stack", string(debug.Stack()))
			clear(w.header)
			w.body, w.status = w.body[:0], 0
			fail(w, http.StatusInternalServerError, "platform operation failed")
		}
	}()
	next.ServeHTTP(w, r)
}

func (a *API) middleware(next http.Handler, opts Options) http.Handler {
	// 启动时间区分不同大厅实例，递增的序号区分同一大厅内的并发请求。
	prefix := strconv.FormatInt(a.started.UnixNano(), 36) + "-"
	return http.HandlerFunc(func(dst http.ResponseWriter, r *http.Request) {
		start := time.Now()
		id := prefix + strconv.FormatUint(a.requests.Add(1), 36)
		a.inFlight.Add(1)
		defer a.inFlight.Add(-1)

		w := responsePool.Get().(*response)
		w.header = dst.Header()
		preflight := r.Method == http.MethodOptions && opts.CORSOrigin != "" &&
			r.Header.Get("Origin") == opts.CORSOrigin && r.Header.Get("Access-Control-Request-Method") != ""
		if preflight {
			w.WriteHeader(http.StatusNoContent)
		} else {
			serveSafely(w, r, next, id)
		}
		// 在恢复异常后统一补齐响应头，受信任的页面也能看到 500 和请求编号。
		setCORS(w.header, r, opts.CORSOrigin, preflight)
		w.header.Add("Vary", "Accept-Encoding")
		w.header.Set("X-Request-Id", id)
		w.header.Set("X-Content-Type-Options", "nosniff")
		if err := w.send(dst, r); err != nil {
			slog.Error("HTTP write failed", "request_id", id, "route", r.Pattern, "error", err)
		}
		if elapsed := time.Since(start); elapsed > 200*time.Millisecond {
			slog.Warn("slow HTTP request", "request_id", id, "method", r.Method,
				"route", r.Pattern, "status", w.status, "duration_ms", elapsed.Milliseconds())
		}
		// 避免偶尔出现的大响应长期占用缓冲区。池里不保留上一个请求的响应头。
		if cap(w.body) <= 64<<10 {
			w.header, w.status, w.body = nil, 0, w.body[:0]
			responsePool.Put(w)
		}
	})
}
