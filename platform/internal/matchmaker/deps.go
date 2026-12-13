package matchmaker

import (
	"platform_srv/internal/catalog"
	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

// New 保留旧的调用方式。未指定目录时，匹配器会使用内置目录。
func New(d *db.DB, c spawner.Config, first, last int) *Manager {
	return NewWithCatalog(d, c, first, last, nil)
}

// NewWithCatalog 把数据库和本机开房器交给匹配器。排队、验票和结算只通过下面的接口操作它们。
func NewWithCatalog(d *db.DB, c spawner.Config, first, last int, cat *catalog.Catalog) *Manager {
	return NewWithDeps(d, processLauncher{}, c, first, last, cat)
}

// Store 只管匹配用到的两件事。开房前读玩家配装，结算时一次保存整场战报。
// 不同房间可能同时调用这些方法。正式环境的 *db.DB 自己管理数据库锁，测试也可以用内存表代替它。
type Store interface {
	Loadout(userID int64) (db.Loadout, error)
	SaveReport(report db.Report) error
}

// 选图、分队和开房都从这里查同一套规则。测试可以直接给出地图和模式，无需在磁盘上准备清单。
type mapRules interface {
	HasMap(id string) bool
	Map(id string) (catalog.MapEntry, bool)
	DefaultModeID() string
	Mode(id string) (catalog.ModeEntry, bool)
	MapAsset(id string, forceV2 bool) (path, crc string)
}

// RoomLauncher 负责探测端口和开房。Start 成功返回时，房间已经可以接收玩家。
// 把端口探测也放在这里，测试就不用占用本机的 UDP 端口。
type RoomLauncher interface {
	FreePort(port int) bool
	Start(cfg spawner.Config, req spawner.Request) (RoomHandle, error)
}

// RoomInfo 是房间就绪时确定的三个值。发票和核对战报要用同一份地图校验值。
type RoomInfo struct {
	MapCRC64 string
	PID      int
	Node     int
}

// RoomHandle 代表一个已就绪的房间。Info 一次取回 PID、NUMA 节点和地图 CRC。
// Wait 等到房间退出，再返回退出错误，对应正式房间的 Err 方法。
// 平台停机时会调用 Kill 请求房间退出，此时后台可能还在执行 Wait。
type RoomHandle interface {
	Info() RoomInfo
	Wait() error
	Kill()
}

// 正式运行时，端口检查和进程启动仍由 spawner 完成。
type processLauncher struct{}

func (processLauncher) FreePort(port int) bool { return spawner.FreePort(port) }

func (processLauncher) Start(cfg spawner.Config, req spawner.Request) (RoomHandle, error) {
	room, err := spawner.Start(cfg, req)
	if err != nil {
		return nil, err
	}
	return processRoom{room}, nil
}

// 嵌入 *spawner.Room 就可以直接沿用它的 Kill 方法。原来的 Err 会等进程退出后才返回。
type processRoom struct{ *spawner.Room }

func (r processRoom) Info() RoomInfo {
	return RoomInfo{MapCRC64: r.MapCRC64, PID: r.PID, Node: r.Node}
}

func (r processRoom) Wait() error { return r.Err() }
