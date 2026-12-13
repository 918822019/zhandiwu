// Package catalog 读取大厅和房间共用的内容清单。启动时读一次，之后每个请求只查询这份目录。
package catalog

import (
	"os"
	"path/filepath"
	"slices"
)

// 读取文件和返回 HTTP 响应都用这些版本名，避免两处拼写不一致。
const (
	WeaponsFormat  = "SWEP_CATALOG v1"
	MapsFormat     = "MAPS_MANIFEST v1"
	ModesFormat    = "MODES_CATALOG v1"
	FactionsFormat = "FACTIONS_CATALOG v1"
	GadgetsFormat  = "GADGETS_CATALOG v1"
	PerksFormat    = "PERKS_CATALOG v1"
)

// WeaponEntry 的 ID 从 0 开始，等于它在 weapons 数组里的位置。中英文名称和简介直接供大厅显示。
type WeaponEntry struct {
	ID                    int64   `json:"id"`
	Slug                  string  `json:"slug"`
	Category              string  `json:"category"`
	NameZH                string  `json:"name_zh"`
	NameEN                string  `json:"name_en"`
	ShortZH               string  `json:"short_zh"`
	ShortEN               string  `json:"short_en"`
	SummaryZH             string  `json:"summary_zh"`
	SummaryEN             string  `json:"summary_en"`
	MuzzleSpeedMPS        float64 `json:"muzzle_speed_mps"`
	Ammo                  int     `json:"ammo"`
	Damage                int     `json:"damage"`
	FireIntervalHalfTicks int     `json:"fire_interval_half_ticks"`
	RecoilQ16             int     `json:"recoil_q16"`
	ReloadTicks           int     `json:"reload_ticks"`
	RaiseTicks            int     `json:"raise_ticks"`
	RPMDisplay            int     `json:"rpm_display"`
	Drag                  float64 `json:"drag"`
	HeadshotMultiplier    float64 `json:"headshot_multiplier"`
	LimbMultiplier        float64 `json:"limb_multiplier"`
	Explosive             bool    `json:"explosive"`
	CanBreach             bool    `json:"can_breach"`
	Automatic             bool    `json:"automatic"`
	SplashRadiusM         float64 `json:"splash_radius_m"`
	VisualArchetype       string  `json:"visual_archetype"`
	AudioProfile          string  `json:"audio_profile"`
}

// 地图坐标按 X、Y、Z 排列，单位是米，Y 轴朝上。出生区的半尺寸指从中心到各边的距离。
type FlagSummary struct {
	Name       string     `json:"name"`
	CenterSimM [3]float64 `json:"center_sim_m"`
	RadiusM    float64    `json:"radius_m"`
}

type SpawnSummary struct {
	Team           int        `json:"team"`
	CenterSimM     [3]float64 `json:"center_sim_m"`
	HalfExtentSimM [3]float64 `json:"half_extent_sim_m"`
}

// MapEntry 保留清单里的相对路径。只有启动房间时才拼出本机绝对路径，不把服务器目录发给玩家。
type MapEntry struct {
	MapID            string         `json:"map_id"`
	Slug             string         `json:"slug,omitempty"`
	NameZH           string         `json:"name_zh"`
	NameEN           string         `json:"name_en"`
	DescriptionZH    string         `json:"description_zh"`
	DescriptionEN    string         `json:"description_en"`
	ThemeID          string         `json:"theme_id"`
	DefaultMode      string         `json:"default_mode"`
	SMAPV2Path       string         `json:"smap_v2_path"`
	MetadataJSONPath string         `json:"metadata_json_path"`
	LegacyV1Path     string         `json:"legacy_v1_path"`
	CRC64V2          string         `json:"crc64_v2"`
	CRC64V1          string         `json:"crc64_v1"`
	FlagCount        int            `json:"flag_count"`
	BuildingCount    int            `json:"building_count"`
	StaticCount      int            `json:"static_count"`
	Flags            []FlagSummary  `json:"flags"`
	Spawns           []SpawnSummary `json:"spawns"`
}

// ModeEntry 中以 Ticks 结尾的数值按模拟步数计时，每秒 60 步。
type ModeEntry struct {
	ID                 string  `json:"id"`
	Slug               string  `json:"slug,omitempty"`
	NameZH             string  `json:"name_zh"`
	NameEN             string  `json:"name_en"`
	StartingTickets    int     `json:"starting_tickets"`
	CaptureRadiusM     float64 `json:"capture_radius_m"`
	BleedIntervalTicks int     `json:"bleed_interval_ticks"`
	RespawnTicks       int     `json:"respawn_ticks"`
	RedeployTicks      int     `json:"redeploy_ticks"`
	SquadSize          int     `json:"squad_size"`
	FriendlyFire       bool    `json:"friendly_fire"`
}

// FactionEntry 保存队伍的显示颜色、小队呼号和默认配装编号。
type FactionEntry struct {
	TeamID           int        `json:"team_id"`
	Slug             string     `json:"slug"`
	NameZH           string     `json:"name_zh"`
	NameEN           string     `json:"name_en"`
	UniformRGB       [3]float64 `json:"uniform_rgb"`
	AccentRGB        [3]float64 `json:"accent_rgb"`
	SignalRGB        [3]float64 `json:"signal_rgb"`
	SquadCallsignsZH []string   `json:"squad_callsigns_zh"`
	SquadCallsignsEN []string   `json:"squad_callsigns_en"`
	DefaultWeaponID  int64      `json:"default_weapon_id"`
}

// Catalog 的字段只在本包内可写。按地图名记录下标，既能快速查找，又能保持清单里的显示顺序。
type Catalog struct {
	dir       string
	mapIndex  map[string]int
	modeIndex map[string]int
	gadgets   []GadgetEntry
	perks     []PerkEntry
	perkMask  int64
	weapons   struct {
		Format     string        `json:"format"`
		BinaryFile string        `json:"binary_file"`
		CRC64      string        `json:"crc64"`
		Weapons    []WeaponEntry `json:"weapons"`
	}
	maps struct {
		Format       string     `json:"format"`
		DefaultMapID string     `json:"default_map_id"`
		Maps         []MapEntry `json:"maps"`
	}
	modes struct {
		Format        string      `json:"format"`
		DefaultModeID string      `json:"default_mode_id"`
		Modes         []ModeEntry `json:"modes"`
	}
	factions struct {
		Format   string         `json:"format"`
		Factions []FactionEntry `json:"factions"`
	}
}

// 编号在加载时已检查为从 0 连续递增，所以只需查边界，负数也会被拒绝。
func (c *Catalog) HasWeapon(id int64) bool { return id >= 0 && id < int64(len(c.weapons.Weapons)) }
func (c *Catalog) WeaponsCRC64() string    { return c.weapons.CRC64 }
func (c *Catalog) DefaultMapID() string    { return c.maps.DefaultMapID }
func (c *Catalog) DefaultModeID() string   { return c.modes.DefaultModeID }

// 入队只需要确认地图存在，不必复制整张地图的据点和出生区。
func (c *Catalog) HasMap(id string) bool {
	_, ok := c.mapIndex[id]
	return ok
}

// 老版清单不列出模式，仍可按默认规则开房。只要提供了模式文件，就以文件中的编号为准。
func (c *Catalog) Mode(id string) (ModeEntry, bool) {
	if i, ok := c.modeIndex[id]; ok {
		return c.modes.Modes[i], true
	}
	if len(c.modes.Modes) == 0 && id == standardModeID {
		return standardMode(), true
	}
	return ModeEntry{}, false
}

func (c *Catalog) HasMode(id string) bool {
	_, ok := c.Mode(id)
	return ok
}

// 切片默认会共用底层数组。把数组复制给调用者，它修改结果时就不会影响下一位玩家。
func (c *Catalog) Weapons() []WeaponEntry { return slices.Clone(c.weapons.Weapons) }
func (c *Catalog) Modes() []ModeEntry     { return slices.Clone(c.modes.Modes) }

func (c *Catalog) Factions() []FactionEntry {
	out := slices.Clone(c.factions.Factions)
	for i := range out {
		out[i].SquadCallsignsZH = slices.Clone(out[i].SquadCallsignsZH)
		out[i].SquadCallsignsEN = slices.Clone(out[i].SquadCallsignsEN)
	}
	return out
}

func (m MapEntry) clone() MapEntry {
	m.Flags = slices.Clone(m.Flags)
	m.Spawns = slices.Clone(m.Spawns)
	return m
}

func (c *Catalog) Map(id string) (MapEntry, bool) {
	i, ok := c.mapIndex[id]
	if !ok {
		return MapEntry{}, false
	}
	return c.maps.Maps[i].clone(), true
}

func (c *Catalog) Maps() []MapEntry {
	out := make([]MapEntry, len(c.maps.Maps))
	for i, m := range c.maps.Maps {
		out[i] = m.clone()
	}
	return out
}

// 内置目录没有外部文件，返回空路径，房间会沿用原来的命令行和校验方式。
func (c *Catalog) WeaponsPath() string {
	if c.dir == "" {
		return ""
	}
	return filepath.Join(c.dir, c.weapons.BinaryFile)
}

// MapAsset 总是成对选择路径和校验值。旧独服只会读 v1，升级后可用一个开关跳过旧文件。
func (c *Catalog) MapAsset(id string, forceV2 bool) (path, crc string) {
	i, ok := c.mapIndex[id]
	if !ok || c.dir == "" {
		return "", ""
	}
	m := c.maps.Maps[i]
	if !forceV2 && m.LegacyV1Path != "" && m.CRC64V1 != "" {
		legacy := filepath.Join(c.dir, m.LegacyV1Path)
		if info, err := os.Stat(legacy); err == nil && info.Mode().IsRegular() {
			return legacy, m.CRC64V1
		}
	}
	return filepath.Join(c.dir, m.SMAPV2Path), m.CRC64V2
}
