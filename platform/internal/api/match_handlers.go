// 文件导读：匹配排队、房票轮询、房间列表与独服战报上报的 HTTP 处理器
// 小白理解：玩家点“开始匹配”调用 enqueue，随后轮询 ticket 等到状态变成 ready 拿到
// 独服 IP/端口与入场令牌；对局结束后，独服回调 report 接口把比分与个人战绩写入数据库。
package api

import (
	"errors"
	"log"
	"net/http"

	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
)

// 向匹配管理器读取排队人数和正在运行的房间摘要。这里的访问不会给查看列表的用户开房或发入场票。
func (a *API) rooms(w http.ResponseWriter, _ *http.Request) {
	queued, rooms := a.matches.Rooms()
	write(w, 200, struct {
		QueuedPlayers int                      `json:"queued_players"`
		ActiveRooms   []matchmaker.RoomSummary `json:"active_rooms"`
	}{queued, rooms})
}

// 详情按房号直接查询。启动中的房间还不能加入，和已经关闭的房间一样不对外展示。
func (a *API) room(w http.ResponseWriter, r *http.Request) {
	room, ok := a.matches.Room(r.PathValue("match_id"))
	if !ok {
		fail(w, 404, "room not found")
		return
	}
	write(w, 200, room)
}

// 放弃本局的入场票，好友派对仍然保留。
func (a *API) leave(w http.ResponseWriter, r *http.Request) {
	id, ok := a.postUser(w, r)
	if !ok {
		return
	}
	if err := a.matches.Leave(id); err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, map[string]string{"status": "idle"})
}

// HTTP 状态码能帮调用方判断下一步。比如房间已结算又提交一次会返回 409，房间进程启动失败则返回 503。
func matchError(w http.ResponseWriter, err error) {
	switch {
	case errors.Is(err, matchmaker.ErrInvalid):
		fail(w, 400, "invalid match data")
	case errors.Is(err, matchmaker.ErrUnauthorized):
		fail(w, 401, "invalid room credentials")
	case errors.Is(err, matchmaker.ErrPartyNotFound):
		fail(w, 404, "party not found")
	case errors.Is(err, matchmaker.ErrConflict):
		fail(w, 409, "room state conflict")
	case errors.Is(err, matchmaker.ErrUnavailable):
		log.Printf("room start failed: %v", err)
		fail(w, 503, "room startup failed")
	default:
		internal(w, err)
	}
}

// 第一个进入队列的玩家可能只得到 queued。等相同策略的玩家凑够，客户端查询 ticket 获得房间地址和自己的 connect_token。
func (a *API) enqueue(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token string `json:"session_token"`
		matchmaker.Policy
	}
	if !read(w, r, &q) {
		return
	}
	id, ok := a.auth(w, r, q.Token)
	if !ok {
		return
	}
	t, err := a.matches.Enqueue(id, q.Policy)
	if err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, t)
}

// 先从请求头或可选 JSON 中核对账号。只有管理器实际取消了排队才返回 cancelled，其余情况返回 idle；客户端无需猜测重复取消是否生效。
func (a *API) cancel(w http.ResponseWriter, r *http.Request) {
	id, ok := a.postUser(w, r)
	if !ok {
		return
	}
	status := "idle"
	if a.matches.Cancel(id) {
		status = "cancelled"
	}
	write(w, 200, map[string]string{"status": status})
}

// 同一玩家可以多次轮询查询票据。这一路只读当前状态，真正的排队动作在 enqueue 路由里。
func (a *API) ticket(w http.ResponseWriter, r *http.Request) {
	id, ok := a.auth(w, r, "")
	if !ok {
		return
	}
	write(w, 200, a.matches.Ticket(id))
}

// 房间优先使用请求头里的凭证，旧版调用者也可以把 report_token 放进 JSON。
func roomSecret(r *http.Request, fallback string) string {
	if token := bearer(r); token != "" {
		return token
	}
	return fallback
}

// 房间代玩家提交入场凭据。这一步同时有房间的 secret 和玩家的 connect_token，前者说明谁在核验，后者说明要核验名单里的哪位玩家。
func (a *API) redeem(w http.ResponseWriter, r *http.Request) {
	var q struct {
		MatchID      string `json:"match_id"`
		RoomToken    string `json:"report_token"`
		ConnectToken string `json:"connect_token"`
	}
	if !read(w, r, &q) {
		return
	}
	p, err := a.matches.Redeem(q.MatchID, roomSecret(r, q.RoomToken), q.ConnectToken)
	if err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, p)
}

// 房间用自己的 report_token 提交整场结果。它和登录会话令牌、发给单个玩家的 connect_token 分别用于不同操作。
func (a *API) report(w http.ResponseWriter, r *http.Request) {
	var q struct {
		RoomToken string `json:"report_token"`
		db.Report
		PlayersAlias []db.PlayerStats `json:"players"`
	}
	if !read(w, r, &q) {
		return
	}
	// 优先读 player_match_stats，同时兼容只发 players 的房间。
	if q.Report.Players == nil {
		q.Report.Players = q.PlayersAlias
	}
	if err := a.matches.Report(roomSecret(r, q.RoomToken), q.Report); err != nil {
		matchError(w, err)
		return
	}
	write(w, 200, map[string]string{"status": "accepted", "match_id": q.MatchID})
}
