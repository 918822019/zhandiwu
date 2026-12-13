package api

import (
	"net/http"

	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/matchmaker"
	"platform_srv/internal/spawner"
)

// AccountStore 提供账号相关的读写操作。Login 也负责在首次登录时注册账号。
// 账号编号来自登录后的会话，玩家不能自行指定要修改谁的配装。
type AccountStore interface {
	Login(username, password string) (int64, db.Loadout, error)
	Loadout(userID int64) (db.Loadout, error)
	PutLoadout(userID int64, loadout db.Loadout) (db.Loadout, error)
	GetProfileHistory(userID int64, limit int) (string, db.CareerSummary, []db.MatchHistoryItem, error)
	Account(userID int64) (db.Account, error)
	ChangePassword(userID int64, oldPassword, newPassword string) error
	Leaderboard(sort string, limit int) ([]db.LeaderboardEntry, error)
	MatchDetail(matchID string) (db.MatchDetail, error)
}

// PartyService 负责维护好友队伍。现在由同一个匹配管理器实现，方便排队时核对队员。
type PartyService interface {
	Party(userID int64) matchmaker.Party
	CreateParty(userID int64, modeID string) (matchmaker.Party, error)
	JoinParty(userID int64, partyID string) (matchmaker.Party, error)
	LeaveParty(userID int64)
}

// MatchService 只列出 HTTP 请求需要的操作。端口分配、开房和回收都由匹配服务自己管理。
type MatchService interface {
	PartyService
	Catalog() *catalog.Catalog
	Rooms() (queued int, rooms []matchmaker.RoomSummary)
	Room(matchID string) (matchmaker.RoomSummary, bool)
	Leave(userID int64) error
	Enqueue(userID int64, policy matchmaker.Policy) (matchmaker.Ticket, error)
	Cancel(userID int64) bool
	Ticket(userID int64) matchmaker.Ticket
	Redeem(matchID, secret, token string) (spawner.Player, error)
	Report(secret string, report db.Report) error
}

// 统计是可选能力。已有的匹配服务和测试替身无需增加方法，也能继续接入。
type matchStatsReader interface {
	Stats() matchmaker.Stats
}

// CatalogReader 让大厅读取六种清单，并按同一份目录检查配装。服务器上的文件路径无需交给 HTTP 层。
type CatalogReader interface {
	WeaponsCRC64() string
	Weapons() []catalog.WeaponEntry
	HasWeapon(id int64) bool
	Gadgets() []catalog.GadgetEntry
	Perks() []catalog.PerkEntry
	HasGadget(id int64) bool
	ValidPerkFlags(flags int64) bool
	DefaultMapID() string
	Maps() []catalog.MapEntry
	DefaultModeID() string
	Modes() []catalog.ModeEntry
	Factions() []catalog.FactionEntry
}

// New 保留原来的两个参数，让大厅和匹配管理器共用一份目录。
func New(d *db.DB, m *matchmaker.Manager) http.Handler {
	return NewWithCatalog(d, m, nil)
}

// NewWithCatalog 兼容只传数据库或只查目录的旧调用方。
// 把空指针直接赋给接口后，接口仍带有类型，和 nil 比较会得到 false。这里先判断指针再赋值。
func NewWithCatalog(d *db.DB, m *matchmaker.Manager, cat *catalog.Catalog) http.Handler {
	var matches MatchService
	if m != nil {
		matches = m
	}
	var reader CatalogReader
	if cat != nil {
		reader = cat
	}
	return NewWithServices(d, matches, reader)
}
