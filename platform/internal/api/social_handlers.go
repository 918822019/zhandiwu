// 文件导读：玩家个人生涯资料、单场战报详情、全服排行榜与派对组队的 HTTP 处理器
// 小白理解：对应游戏菜单里的“生涯/排行榜”与“派对组队”页面，查询接口从 SQLite 汇总
// 历史战绩，派对接口把同组好友绑定在一起以便一起进入匹配队列。
package api

import (
	"cmp"
	"errors"
	"net/http"
	"strconv"

	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
)

// 账号接口也可单独运行。此时没有匹配服务，玩家自然没有派对。
func (a *API) currentParty(id int64) matchmaker.Party {
	if a.matches == nil {
		return matchmaker.Party{Members: []int64{}}
	}
	return a.matches.Party(id)
}

func (a *API) party(w http.ResponseWriter, r *http.Request) {
	if id, ok := a.auth(w, r, ""); ok {
		write(w, 200, a.currentParty(id))
	}
}

func (a *API) createParty(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token  string `json:"session_token"`
		ModeID string `json:"mode_id"`
	}
	if !decodeBody(w, r, &q, true) {
		return
	}
	id, ok := a.authWithHeader(w, r, q.Token)
	if !ok {
		return
	}
	p, err := a.matches.CreateParty(id, q.ModeID)
	if err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, p)
}

// 只接受邀请码。要加入的账号由当前会话确定，不能替其他人报名。
func (a *API) joinParty(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token   string `json:"session_token"`
		PartyID string `json:"party_id"`
	}
	if !read(w, r, &q) {
		return
	}
	id, ok := a.authWithHeader(w, r, q.Token)
	if !ok {
		return
	}
	p, err := a.matches.JoinParty(id, q.PartyID)
	if err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, p)
}

func (a *API) leaveParty(w http.ResponseWriter, r *http.Request) {
	if id, ok := a.postUser(w, r); ok {
		a.matches.LeaveParty(id)
		write(w, 200, map[string]string{"status": "left"})
	}
}

// 排序字段由数据库层根据白名单选择。请求中的原始文字不能用作 SQL 片段。
func (a *API) leaderboard(w http.ResponseWriter, r *http.Request) {
	limit, ok := readLimit(w, r)
	if !ok {
		return
	}
	sort := cmp.Or(r.URL.Query().Get("sort"), "kills")
	rows, err := a.accounts.Leaderboard(sort, limit)
	if errors.Is(err, db.ErrInvalidSort) {
		fail(w, 400, "invalid sort")
		return
	}
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, map[string]any{"sort": sort, "limit": limit, "players": rows})
}

func (a *API) matchDetail(w http.ResponseWriter, r *http.Request) {
	detail, err := a.accounts.MatchDetail(r.PathValue("match_id"))
	if errors.Is(err, db.ErrNotFound) {
		fail(w, 404, "match not found")
		return
	}
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, detail)
}

// 先确认登录账号，再读取历史查询的条数（省略时为 20）。把生涯汇总和最近对局一起返回，供个人资料页显示。
func (a *API) profileHistory(w http.ResponseWriter, r *http.Request) {
	id, ok := a.auth(w, r, "")
	if !ok {
		return
	}
	a.profile(w, r, id)
}

// 公开资料和本人历史共用相同的只读字段，避免把会话、密码摘要或配装带到公开响应中。
func (a *API) publicProfile(w http.ResponseWriter, r *http.Request) {
	id, err := strconv.ParseInt(r.PathValue("user_id"), 10, 64)
	if err != nil || id <= 0 {
		fail(w, 400, "invalid user_id")
		return
	}
	a.profile(w, r, id)
}

func readLimit(w http.ResponseWriter, r *http.Request) (int, bool) {
	limit := 20
	if raw := r.URL.Query().Get("limit"); raw != "" {
		n, err := strconv.Atoi(raw)
		if err != nil {
			fail(w, 400, "limit must be an integer")
			return 0, false
		}
		limit = min(100, max(1, n))
	}
	return limit, true
}

func (a *API) profile(w http.ResponseWriter, r *http.Request, id int64) {
	limit, ok := readLimit(w, r)
	if !ok {
		return
	}
	username, career, matches, err := a.accounts.GetProfileHistory(id, limit)
	if errors.Is(err, db.ErrNotFound) {
		fail(w, 404, "player not found")
		return
	}
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, struct {
		UserID   int64                 `json:"user_id"`
		Username string                `json:"username"`
		Career   db.CareerSummary      `json:"career"`
		Matches  []db.MatchHistoryItem `json:"matches"`
	}{id, username, career, matches})
}
