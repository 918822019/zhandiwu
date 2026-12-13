// 文件导读：账号认证与会话管理 HTTP 处理器（登录、改密、登出、会话令牌签发与校验）
// 小白理解：客户端首次连大厅时调用 POST /api/v1/auth/login，拿到 24 小时有效的
// session_token，之后保存配装、匹配排队和查询战绩都凭这枚令牌验明身份。
package api

import (
	"errors"
	"fmt"
	"net/http"
	"strings"
	"time"

	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
)

const (
	sessionLifetime = 24 * time.Hour
	sweepInterval   = time.Minute
)

// 会话把登录凭证和账号、过期时间关联起来。平台重启会清空会话，账号和配装仍保存在 SQLite 中。
type session struct {
	id      int64
	expires time.Time
}

// Bearer Token 是“谁拿着就能用”的凭证。玩家在 Authorization 请求头中带登录令牌，房间在同一位置带自己的结算令牌。
func bearer(r *http.Request) string {
	a := r.Header.Get("Authorization")
	if scheme, token, ok := strings.Cut(a, " "); ok && strings.EqualFold(scheme, "Bearer") {
		return token
	}
	return ""
}

// 调用前要持有 mu。登录或查验凭证时顺手清理连本人都不再使用的旧令牌，服务空闲时无需另开后台任务。
func (a *API) sweepExpiredLocked(now time.Time) {
	// 短时间内可能有很多人登录或查票。每分钟最多遍历一次整张表，其他请求只需比较时间。
	if now.Before(a.nextSweep) {
		return
	}
	a.removeExpiredLocked(now)
}

// 新令牌都在签发 24 小时后过期。记下仍有效令牌里最早的到期时间，
// 监控频繁取数时，只要没到这个时间，就能直接读表长。
func (a *API) removeExpiredLocked(now time.Time) {
	a.firstExpiry = now.Add(sessionLifetime)
	for token, s := range a.sessions {
		if !now.Before(s.expires) {
			delete(a.sessions, token)
		} else if s.expires.Before(a.firstExpiry) {
			a.firstExpiry = s.expires
		}
	}
	a.nextSweep = now.Add(sweepInterval)
}

func (a *API) activeSessions() int {
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now()
	if !now.Before(a.firstExpiry) {
		a.removeExpiredLocked(now)
	}
	return len(a.sessions)
}

func (a *API) storeSession(token string, id int64) {
	a.mu.Lock()
	// defer 会在函数返回时执行解锁。随机数生成、数据库查询和发送响应都放在这段锁的范围之外。
	defer a.mu.Unlock()
	now := time.Now()
	a.sweepExpiredLocked(now)
	a.sessions[token] = session{id: id, expires: now.Add(sessionLifetime)}
}

func (a *API) sessionID(token string) (int64, bool) {
	a.mu.Lock()
	defer a.mu.Unlock()
	now := time.Now()
	a.sweepExpiredLocked(now)
	s, ok := a.sessions[token]
	// 即使下一轮清理还没到，也要立即拒绝本次请求携带的过期令牌。
	if ok && !now.Before(s.expires) {
		delete(a.sessions, token)
		return 0, false
	}
	return s.id, ok
}

// 允许通过网址传令牌的接口才走这里。取消排队只接受请求头或 JSON，所以它直接调用 authWithHeader。
func (a *API) auth(w http.ResponseWriter, r *http.Request, body string) (int64, bool) {
	if body == "" {
		body = r.URL.Query().Get("session_token")
	}
	return a.authWithHeader(w, r, body)
}

// 按请求头、备用参数的顺序查找令牌。过期的会话会在锁内删除，只有仍有效的令牌才返回账号 ID。
func sessionToken(r *http.Request, fallback string) string {
	t := bearer(r)
	if t == "" {
		t = r.Header.Get("X-Session-Token")
	}
	if t == "" {
		t = fallback
	}
	return t
}

func (a *API) authWithHeader(w http.ResponseWriter, r *http.Request, fallback string) (int64, bool) {
	id, ok := a.sessionID(sessionToken(r, fallback))
	if !ok {
		fail(w, 401, "invalid or expired session")
		return 0, false
	}
	return id, true
}

// 首次登录会创建账号。核对密码成功后才为本次登录生成新令牌，同一账号可以同时拥有多个有效会话。
func (a *API) login(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Username string `json:"username"`
		Password string `json:"password"`
	}
	if !read(w, r, &q) {
		return
	}
	q.Username = strings.TrimSpace(q.Username)
	if q.Username == "" || len(q.Username) > 128 || q.Password == "" || len(q.Password) > 1024 || strings.ContainsRune(q.Username, 0) {
		fail(w, 400, "invalid username or password")
		return
	}
	id, l, token, err := a.startSession(q.Username, q.Password)
	if errors.Is(err, db.ErrCredentials) {
		fail(w, 401, "invalid credentials")
		return
	}
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, struct {
		UserID       int64      `json:"user_id"`
		SessionToken string     `json:"session_token"`
		Loadout      db.Loadout `json:"loadout"`
	}{id, token, l})
}

// 校验账号和签发会话之间不允许插入改密操作。发送响应时已经释放锁，慢连接不会阻塞改密。
func (a *API) startSession(username, password string) (int64, db.Loadout, string, error) {
	a.credentials.RLock()
	defer a.credentials.RUnlock()
	id, l, err := a.accounts.Login(username, password)
	if err != nil {
		return 0, db.Loadout{}, "", err
	}
	token, err := db.RandomHex(32)
	if err != nil {
		return 0, db.Loadout{}, "", fmt.Errorf("generate session token: %w", err)
	}
	a.storeSession(token, id)
	return id, l, token, nil
}

// 没有其他参数的操作允许空正文。登录凭据可放在请求头或 JSON 中，避免出现在网址里。
func (a *API) postUser(w http.ResponseWriter, r *http.Request) (int64, bool) {
	var q struct {
		Token string `json:"session_token"`
	}
	if !decodeBody(w, r, &q, true) {
		return 0, false
	}
	return a.authWithHeader(w, r, q.Token)
}

func (a *API) logout(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token string `json:"session_token"`
	}
	if !decodeBody(w, r, &q, true) {
		return
	}
	token := sessionToken(r, q.Token)
	a.mu.Lock()
	s, found := a.sessions[token]
	delete(a.sessions, token)
	a.mu.Unlock()
	if !found || !time.Now().Before(s.expires) {
		fail(w, 401, "invalid or expired session")
		return
	}
	write(w, 200, map[string]string{"status": "logged_out"})
}

func (a *API) password(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token   string `json:"session_token"`
		Old     string `json:"old_password"`
		New     string `json:"new_password"`
		Refresh bool   `json:"refresh_session"`
	}
	if !read(w, r, &q) {
		return
	}
	if q.Old == "" || q.New == "" || len(q.Old) > 1024 || len(q.New) > 1024 {
		fail(w, 400, "invalid password")
		return
	}
	token, err := a.changePassword(sessionToken(r, q.Token), q.Old, q.New, q.Refresh)
	if errors.Is(err, db.ErrCredentials) {
		fail(w, 401, "invalid credentials")
		return
	}
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, struct {
		Status string `json:"status"`
		Token  string `json:"session_token,omitempty"`
	}{"updated", token})
}

// 改密后吊销其他设备上的会话。若请求换发，先备好随机令牌，生成失败时不改变密码。
func (a *API) changePassword(token, oldPassword, newPassword string, refresh bool) (string, error) {
	a.credentials.Lock()
	defer a.credentials.Unlock()
	id, ok := a.sessionID(token)
	if !ok {
		return "", db.ErrCredentials
	}
	var next string
	if refresh {
		var err error
		next, err = db.RandomHex(32)
		if err != nil {
			return "", err
		}
	}
	if err := a.accounts.ChangePassword(id, oldPassword, newPassword); err != nil {
		return "", err
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	for key, s := range a.sessions {
		if s.id == id && (refresh || key != token) {
			delete(a.sessions, key)
		}
	}
	if refresh {
		a.sessions[next] = session{id: id, expires: time.Now().Add(sessionLifetime)}
	}
	return next, nil
}

// 只有本人能看到自己的配装和派对邀请码。账号结构只包含允许返回的基本资料。
func (a *API) me(w http.ResponseWriter, r *http.Request) {
	id, ok := a.auth(w, r, "")
	if !ok {
		return
	}
	account, err := a.accounts.Account(id)
	if err != nil {
		internal(w, err)
		return
	}
	l, err := a.accounts.Loadout(id)
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, struct {
		db.Account
		Loadout db.Loadout       `json:"loadout"`
		Party   matchmaker.Party `json:"party"`
	}{account, l, a.currentParty(id)})
}
