// 文件导读：玩家战前配装的 HTTP 查询与保存处理器（GET/PUT /api/v1/loadout）
// 小白理解：玩家在大厅选好主武器、战术道具和被动技能后点“保存配装”，请求就会
// 走到这里。校验通过后写入 SQLite，稍后匹配开房时会随名单（BF_ROSTER_JSON）发给独服。
package api

import (
	"net/http"

	"platform_srv/internal/db"
)

// 读取当前登录账号的配装。账号 ID 完全由会话令牌解析，无需客户端传 user_id，防止越权读取他人配装。
func (a *API) getLoadout(w http.ResponseWriter, r *http.Request) {
	id, ok := a.auth(w, r, "")
	if !ok {
		return
	}
	l, err := a.accounts.Loadout(id)
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, l)
}

// 保存整份配装：先校验登录令牌，再对照当前内容目录检查武器/道具编号与技能掩码合法性，最后落库返回。
func (a *API) putLoadout(w http.ResponseWriter, r *http.Request) {
	var q struct {
		Token string `json:"session_token"`
		db.Loadout
	}
	if !read(w, r, &q) {
		return
	}
	id, ok := a.auth(w, r, q.Token)
	if !ok {
		return
	}
	l := q.Loadout
	// 以大厅加载的内容目录为准：未加载外部目录时仅接受内置 0..3 号武器，加载 Wave 11 目录后接受 0..7。
	if !a.catalog.HasWeapon(l.PrimaryWeaponID) || !a.catalog.HasGadget(l.GadgetID) || !a.catalog.ValidPerkFlags(l.PerkFlags) {
		fail(w, 400, "invalid loadout")
		return
	}
	l, err := a.accounts.PutLoadout(id, l)
	if err != nil {
		internal(w, err)
		return
	}
	write(w, 200, l)
}
