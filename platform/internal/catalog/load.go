package catalog

import (
	"cmp"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"regexp"
	"strings"
	"unicode/utf8"

	"platform_srv/internal/formatutil"
)

// LoadDir 先把所有文件读进一个新目录。任何一步失败都不交出半份数据，调用方可以明确决定是否回退。
func LoadDir(dir string) (*Catalog, error) {
	root, err := filepath.Abs(dir)
	if err != nil {
		return nil, err
	}
	c := &Catalog{dir: root}
	if err := readJSON(root, "weapons_catalog.json", &c.weapons); err != nil {
		return nil, err
	}
	if err := c.checkWeapons(); err != nil {
		return nil, fmt.Errorf("weapons_catalog.json: %w", err)
	}
	if err := readJSON(root, "maps_manifest.json", &c.maps); err != nil {
		return nil, err
	}
	if err := c.checkMaps(); err != nil {
		return nil, fmt.Errorf("maps_manifest.json: %w", err)
	}

	// 可选文件可以不存在。如果文件已写出但内容有错，仍要告诉维护者具体是哪个文件。
	if err := readJSON(root, "modes_catalog.json", &c.modes); errors.Is(err, os.ErrNotExist) {
		c.modes.Modes = []ModeEntry{}
		c.modes.DefaultModeID = standardModeID
	} else if err != nil {
		return nil, err
	} else if err := c.checkModes(); err != nil {
		return nil, fmt.Errorf("modes_catalog.json: %w", err)
	}
	// 必须等模式加载完成再核对每张地图，避免玩家选图后才发现无法开房。
	for _, m := range c.maps.Maps {
		if !c.HasMode(m.DefaultMode) {
			return nil, fmt.Errorf("maps_manifest.json: %s 的 default_mode %q 不存在", m.MapID, m.DefaultMode)
		}
	}
	if err := readJSON(root, "factions_catalog.json", &c.factions); errors.Is(err, os.ErrNotExist) {
		c.factions.Factions = []FactionEntry{}
	} else if err != nil {
		return nil, err
	} else if err := c.checkFactions(); err != nil {
		return nil, fmt.Errorf("factions_catalog.json: %w", err)
	}
	if err := c.loadGadgets(); err != nil {
		return nil, err
	}
	if err := c.loadPerks(); err != nil {
		return nil, err
	}
	return c, nil
}

func readJSON(dir, name string, dst any) error {
	data, err := os.ReadFile(filepath.Join(dir, name))
	if err != nil {
		return err
	}
	if !utf8.Valid(data) {
		return fmt.Errorf("%s: 文件不是有效的 UTF-8", name)
	}
	if err := json.Unmarshal(data, dst); err != nil {
		return fmt.Errorf("%s: %w", name, err)
	}
	// 直接读进结构体会把缺少的 id 当成 0，把缺少的开关当成 false。再对照原始键名检查一遍。
	var raw any
	if err := json.Unmarshal(data, &raw); err != nil {
		return fmt.Errorf("%s: %w", name, err)
	}
	return checkFields(raw, reflect.TypeOf(dst).Elem(), name)
}

// 从结构体的 json 标签取必填字段名，这样每增加一个字段就不用再维护第二份清单。
// 类型由上面的 Unmarshal 检查。这里还要拒绝 null，以及不足或超过三个数的坐标和颜色。
func checkFields(raw any, typ reflect.Type, path string) error {
	if raw == nil {
		return fmt.Errorf("%s 缺失或为 null", path)
	}
	switch typ.Kind() {
	case reflect.Struct:
		obj := raw.(map[string]any)
		for i := 0; i < typ.NumField(); i++ {
			field := typ.Field(i)
			// 老地图和模式用编号作短名称，没有单独的 slug 字段。可选字段允许省略，显式 null 仍要拒绝。
			key, option, _ := strings.Cut(field.Tag.Get("json"), ",")
			if _, exists := obj[key]; !exists && option == "omitempty" {
				continue
			}
			if err := checkFields(obj[key], field.Type, path+"."+key); err != nil {
				return err
			}
		}
	case reflect.Slice, reflect.Array:
		items := raw.([]any)
		if typ.Kind() == reflect.Array && len(items) != typ.Len() {
			return fmt.Errorf("%s 必须有 %d 个数", path, typ.Len())
		}
		for i, item := range items {
			if err := checkFields(item, typ.Elem(), fmt.Sprintf("%s[%d]", path, i)); err != nil {
				return err
			}
		}
	}
	return nil
}

// 主题名只用小写字母、数字、下划线或短横线。其余两个标识使用可见的 ASCII 字符。
var (
	themeID = regexp.MustCompile(`^[a-z0-9_-]{1,64}$`)
	asciiID = regexp.MustCompile(`^[!-~]+$`)
)

func (c *Catalog) checkWeapons() error {
	doc := &c.weapons
	if doc.Format != WeaponsFormat || doc.BinaryFile != "weapons.simwep" || len(doc.Weapons) < 1 || len(doc.Weapons) > 64 {
		return errors.New("请检查 format、binary_file 和 weapons 数量（1 到 64）")
	}
	// 武器和地图清单都在读取时补齐校验值，后面就能直接比较字符串。
	crc, err := formatutil.NormalizeCRC(doc.CRC64)
	if err != nil {
		return errors.New("crc64 必须是十六进制校验值")
	}
	doc.CRC64 = crc
	seen := make(map[string]bool)
	for i, w := range doc.Weapons {
		// 和数组下标逐个比较，可以同时发现编号重复、跳号和乱序。
		if w.ID != int64(i) {
			return fmt.Errorf("weapons[%d].id 应为 %d，实际为 %d", i, i, w.ID)
		}
		if len(w.Slug) > 23 || !asciiID.MatchString(w.Slug) || seen[w.Slug] {
			return fmt.Errorf("weapons[%d].slug 必须是 1 到 23 个可见 ASCII 字符且不能重复", i)
		}
		seen[w.Slug] = true
		if w.Ammo < 1 || w.Ammo > 250 || w.Damage < 1 || w.Damage > 255 ||
			w.FireIntervalHalfTicks < 2 || w.FireIntervalHalfTicks > 600 || w.RecoilQ16 < 0 || w.RecoilQ16 > 2048 ||
			w.ReloadTicks < 1 || w.ReloadTicks > 600 || w.RaiseTicks < 0 || w.RaiseTicks > 60 ||
			w.RPMDisplay < 0 || w.RPMDisplay > 65535 || w.MuzzleSpeedMPS < 1 || w.MuzzleSpeedMPS > 2000 ||
			w.Drag < 0 || w.Drag > 2 || w.HeadshotMultiplier < 1 || w.HeadshotMultiplier > 5 ||
			w.LimbMultiplier < 0.1 || w.LimbMultiplier > 2 || w.SplashRadiusM < 0 || w.SplashRadiusM > 25 ||
			(!w.Explosive && w.SplashRadiusM != 0) {
			return fmt.Errorf("weapons[%d] 数值超出 SWEP v1 允许的范围", i)
		}
	}
	return nil
}

// 清单中的文件名必须相对于内容目录，不能用绝对路径或 .. 指向目录外的文件。
func localFile(path string) bool {
	return filepath.IsLocal(path) && filepath.Clean(path) != "." && !strings.ContainsRune(path, 0)
}

func (c *Catalog) checkMaps() error {
	doc := &c.maps
	if doc.Format != MapsFormat || len(doc.Maps) == 0 {
		return errors.New("format 不正确或 maps 为空")
	}
	c.mapIndex = make(map[string]int, len(doc.Maps))
	slugs := make(map[string]bool)
	for i := range doc.Maps {
		m := &doc.Maps[i]
		if strings.TrimSpace(m.MapID) == "" || strings.ContainsRune(m.MapID, 0) || c.HasMap(m.MapID) {
			return fmt.Errorf("maps[%d].map_id 无效或重复", i)
		}
		slug := cmp.Or(m.Slug, m.MapID)
		if (m.Slug != "" && !asciiID.MatchString(m.Slug)) || slugs[slug] {
			return fmt.Errorf("maps[%d].slug 无效或重复", i)
		}
		slugs[slug] = true
		if (m.LegacyV1Path == "") != (m.CRC64V1 == "") {
			return fmt.Errorf("%s 的 legacy_v1_path 与 crc64_v1 必须同时填写或同时留空", m.MapID)
		}
		if !localFile(m.SMAPV2Path) || !localFile(m.MetadataJSONPath) || (m.LegacyV1Path != "" && !localFile(m.LegacyV1Path)) {
			return fmt.Errorf("%s 的地图文件路径无效", m.MapID)
		}
		crc, err := formatutil.NormalizeCRC(m.CRC64V2)
		if err != nil {
			return fmt.Errorf("%s 的 crc64_v2 无效", m.MapID)
		}
		m.CRC64V2 = crc
		// 没有旧版成品时 crc64_v1 为空，不能把空串误当成全零校验值。
		if m.CRC64V1 != "" {
			crc, err = formatutil.NormalizeCRC(m.CRC64V1)
			if err != nil {
				return fmt.Errorf("%s 的 crc64_v1 无效", m.MapID)
			}
			m.CRC64V1 = crc
		}
		if !themeID.MatchString(m.ThemeID) || !asciiID.MatchString(m.DefaultMode) || len(m.DefaultMode) > 64 ||
			m.StaticCount < 0 || m.StaticCount > 128 || m.BuildingCount < 0 || m.BuildingCount > 16 ||
			m.FlagCount != len(m.Flags) || len(m.Flags) > 8 || len(m.Spawns) > 16 {
			return fmt.Errorf("%s 的模式、主题或地图数量字段无效", m.MapID)
		}
		for _, f := range m.Flags {
			if f.Name == "" || len(f.Name) > 16 || f.RadiusM <= 0 {
				return fmt.Errorf("%s 的据点名称或半径无效", m.MapID)
			}
		}
		for _, s := range m.Spawns {
			h := s.HalfExtentSimM
			if s.Team < 0 || s.Team > 1 || h[0] <= 0 || h[1] <= 0 || h[2] <= 0 {
				return fmt.Errorf("%s 的出生区队伍或尺寸无效", m.MapID)
			}
		}
		c.mapIndex[m.MapID] = i
	}
	if !c.HasMap(doc.DefaultMapID) {
		return errors.New("default_map_id 对应的地图不存在")
	}
	return nil
}

// 模式和阵营自带编号，读入时检查重复项和指向其他清单的编号。
func (c *Catalog) checkModes() error {
	c.modeIndex = make(map[string]int, len(c.modes.Modes))
	slugs := make(map[string]bool)
	for i, mode := range c.modes.Modes {
		if _, exists := c.modeIndex[mode.ID]; exists || !asciiID.MatchString(mode.ID) || len(mode.ID) > 64 {
			return fmt.Errorf("modes[%d].id 无效或重复", i)
		}
		slug := cmp.Or(mode.Slug, mode.ID)
		if !asciiID.MatchString(slug) || slugs[slug] {
			return fmt.Errorf("modes[%d].slug 无效或重复", i)
		}
		// 一局最多 64 人，按两队均分后，一个小队最多容纳 32 人。
		if mode.StartingTickets < 1 || mode.StartingTickets > 2000 || mode.CaptureRadiusM <= 0 ||
			mode.BleedIntervalTicks <= 0 || mode.RespawnTicks <= 0 || mode.RedeployTicks <= 0 ||
			mode.SquadSize < 1 || mode.SquadSize > 32 {
			return fmt.Errorf("模式 %s 的票数、据点半径、计时步数或小队人数越界", mode.ID)
		}
		slugs[slug] = true
		c.modeIndex[mode.ID] = i
	}
	if _, ok := c.modeIndex[c.modes.DefaultModeID]; c.modes.Format != ModesFormat || !ok {
		return errors.New("format 或 default_mode_id 无效")
	}
	return nil
}

func (c *Catalog) checkFactions() error {
	if c.factions.Format != FactionsFormat {
		return errors.New("format 无效")
	}
	var seen [2]bool
	slugs := make(map[string]bool)
	for _, f := range c.factions.Factions {
		if f.TeamID < 0 || f.TeamID > 1 || seen[f.TeamID] || !c.HasWeapon(f.DefaultWeaponID) {
			return errors.New("team_id 重复、越界或 default_weapon_id 不存在")
		}
		if !asciiID.MatchString(f.Slug) || slugs[f.Slug] {
			return errors.New("阵营 slug 无效或重复")
		}
		for _, color := range [][3]float64{f.UniformRGB, f.AccentRGB, f.SignalRGB} {
			for _, channel := range color {
				if channel < 0 || channel > 255 {
					return fmt.Errorf("阵营 %s 的红、绿、蓝三个分量都应在 0 到 255 之间", f.Slug)
				}
			}
		}
		slugs[f.Slug] = true
		seen[f.TeamID] = true
	}
	return nil
}
