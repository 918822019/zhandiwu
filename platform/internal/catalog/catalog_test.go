package catalog

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
)

// 把测试清单复制到临时目录。每个用例只改自己的副本，既不依赖真实烘焙进度，也不碰玩家文件。
func fixture(t *testing.T, optional bool) string {
	t.Helper()
	dir := t.TempDir()
	files := []string{"weapons_catalog.json", "maps_manifest.json"}
	if optional {
		files = append(files, "modes_catalog.json", "factions_catalog.json")
	}
	for _, name := range files {
		b, err := os.ReadFile(filepath.Join("testdata", name))
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, name), b, 0600); err != nil {
			t.Fatal(err)
		}
	}
	return dir
}

func TestDefault(t *testing.T) {
	c := Default()
	if c.HasWeapon(-1) || c.HasWeapon(4) || len(c.Weapons()) != 4 {
		t.Fatal("unexpected legacy weapon range")
	}
	for i, slug := range []string{"assault_rifle", "bolt_sniper", "submachine_gun", "rocket_launcher"} {
		w := c.Weapons()[i]
		if !c.HasWeapon(int64(i)) || w.ID != int64(i) || w.Slug != slug {
			t.Fatalf("weapon %d: %+v", i, w)
		}
	}
	m, ok := c.Map(c.DefaultMapID())
	if !ok || len(c.Maps()) != 1 || m.MapID != "rotterdam_greybox" || m.CRC64V1 != "1220a8a3b0313eac" {
		t.Fatalf("legacy map: %+v", m)
	}
	// 没有内容目录时，不能给模拟房间强加外部文件或指定校验值。
	if path, crc := c.MapAsset(m.MapID, false); path != "" || crc != "" || c.WeaponsPath() != "" {
		t.Fatalf("unexpected legacy asset override: %q, %q, %q", path, crc, c.WeaponsPath())
	}
}

func TestLoadDir(t *testing.T) {
	c, err := LoadDir("testdata")
	if err != nil {
		t.Fatal(err)
	}
	if !c.HasWeapon(4) || c.HasWeapon(5) || c.HasWeapon(-1) || len(c.Weapons()) != 5 ||
		c.Weapons()[4].Slug != "lmg_support" || c.WeaponsCRC64() != "1122334455667788" {
		t.Fatalf("unexpected weapons: %+v", c.Weapons())
	}
	m, ok := c.Map("proving_ground")
	if !ok || m.ThemeID != "training_range" || len(m.Spawns) != 2 || len(c.Maps()) != 2 || c.DefaultMapID() != "rotterdam_greybox" {
		t.Fatalf("unexpected maps: %+v", c.Maps())
	}
	if _, ok := c.Map("unknown"); ok {
		t.Fatal("unknown map was found")
	}
	root, err := filepath.Abs("testdata")
	if err != nil {
		t.Fatal(err)
	}
	path, crc := c.MapAsset(m.MapID, false)
	if path != filepath.Join(root, "maps", "proving_ground.simmap") || crc != "fedcba9876543210" ||
		c.WeaponsPath() != filepath.Join(root, "weapons.simwep") {
		t.Fatalf("unexpected room assets: %s %s %s", path, crc, c.WeaponsPath())
	}
	if c.DefaultModeID() != "conquest_standard" || len(c.Modes()) != 1 || c.Modes()[0].StartingTickets != 200 ||
		len(c.Factions()) != 2 || c.Factions()[1].DefaultWeaponID != 4 {
		t.Fatalf("unexpected optional catalogs: %+v, %+v", c.Modes(), c.Factions())
	}
}

func TestReadOnly(t *testing.T) {
	c, err := LoadDir("testdata")
	if err != nil {
		t.Fatal(err)
	}
	// 修改拿到的每种结果，再次查询时应当还是原始内容。尤其注意结构体里嵌套的切片。
	c.Weapons()[0].Slug = "changed"
	c.Modes()[0].StartingTickets = -1
	c.Maps()[0].Flags[0].Name = "changed"
	m, _ := c.Map(c.DefaultMapID())
	m.Spawns[0].CenterSimM[0] = 99
	c.Factions()[0].SquadCallsignsZH[0] = "已改"
	c.Factions()[0].SquadCallsignsEN[0] = "changed"
	if c.Weapons()[0].Slug != "assault_rifle" || c.Modes()[0].StartingTickets != 200 ||
		c.Maps()[0].Flags[0].Name != "A" || c.Maps()[0].Spawns[0].CenterSimM[0] != -26 ||
		c.Factions()[0].SquadCallsignsZH[0] != "蓝鲸" || c.Factions()[0].SquadCallsignsEN[0] != "Whale" {
		t.Fatal("caller changed shared catalog")
	}
}

func TestOptionalFilesAndLegacyMap(t *testing.T) {
	dir := fixture(t, false)
	c, err := LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if c.Modes() == nil || c.Factions() == nil || len(c.Modes()) != 0 || len(c.Factions()) != 0 {
		t.Fatal("missing optional catalogs should return empty lists")
	}
	// 清单里有 v1 路径，但磁盘上可能只有 v2。出现旧文件后再开房，路径和校验值要一起切换。
	check := func(force bool, wantPath, wantCRC string) {
		t.Helper()
		path, crc := c.MapAsset(c.DefaultMapID(), force)
		if path != filepath.Join(dir, wantPath) || crc != wantCRC {
			t.Fatalf("force v2=%t: got %q, %q", force, path, crc)
		}
	}
	check(false, "maps/rotterdam_greybox.simmap", "0123456789abcdef")
	if err := os.WriteFile(filepath.Join(dir, "rotterdam_greybox.simmap"), nil, 0600); err != nil {
		t.Fatal(err)
	}
	check(false, "rotterdam_greybox.simmap", "1220a8a3b0313eac")
	check(true, "maps/rotterdam_greybox.simmap", "0123456789abcdef")
}

// 只改一个 JSON 字段，把合法输入变成边界值或错误样本。用键名定位，不依赖原文件的空格和换行。
func editDocument(t *testing.T, dir, file string, edit func(map[string]any)) {
	t.Helper()
	path := filepath.Join(dir, file)
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	if err := json.Unmarshal(data, &doc); err != nil {
		t.Fatal(err)
	}
	edit(doc)
	data, err = json.Marshal(doc)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, data, 0600); err != nil {
		t.Fatal(err)
	}
}

func TestNormalizeCRC(t *testing.T) {
	dir := fixture(t, false)
	editDocument(t, dir, "weapons_catalog.json", func(d map[string]any) { d["crc64"] = "0XAb" })
	editDocument(t, dir, "maps_manifest.json", func(d map[string]any) {
		m := d["maps"].([]any)[0].(map[string]any)
		m["crc64_v1"], m["crc64_v2"] = "A", "0xBc"
	})
	c, err := LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	m, _ := c.Map(c.DefaultMapID())
	if m.CRC64V1 != "000000000000000a" || m.CRC64V2 != "00000000000000bc" || c.WeaponsCRC64() != "00000000000000ab" {
		t.Fatalf("CRC: %q %q %q", m.CRC64V1, m.CRC64V2, c.WeaponsCRC64())
	}
}

func TestRejectBrokenFiles(t *testing.T) {
	if _, err := LoadDir(t.TempDir()); err == nil {
		t.Fatal("accepted empty directory")
	}
	for _, file := range []string{"weapons_catalog.json", "maps_manifest.json", "modes_catalog.json", "factions_catalog.json", "gadgets_catalog.json", "perks_catalog.json"} {
		dir := fixture(t, true)
		if err := os.WriteFile(filepath.Join(dir, file), []byte("{"), 0600); err != nil {
			t.Fatal(err)
		}
		if c, err := LoadDir(dir); err == nil || c != nil || !strings.Contains(err.Error(), file) {
			t.Errorf("malformed %s: %v", file, err)
		}
	}
}

func TestRejectInvalidFields(t *testing.T) {
	const weapons = "weapons_catalog.json"
	const maps = "maps_manifest.json"
	// id=0 和 automatic=false 本身合法，但漏填或写成 null 都应该报错。
	for _, tc := range []struct {
		file, list, field string
		index             int
		value             any
	}{
		{weapons, "", "format", 0, "v2"},
		{weapons, "", "binary_file", 0, "../weapons.simwep"},
		{weapons, "", "crc64", 0, "10000000000000000"},
		{weapons, "", "weapons", 0, []any{}},
		{weapons, "weapons", "id", 0, nil},
		{weapons, "weapons", "automatic", 1, json.RawMessage("null")},
		{weapons, "weapons", "slug", 2, ""},
		{weapons, "weapons", "slug", 2, "assault_rifle"},
		{weapons, "weapons", "id", 4, 3},
		{weapons, "weapons", "id", 4, 5},
		{weapons, "weapons", "id", 0, -1},
		{weapons, "weapons", "ammo", 0, 251},
		{weapons, "weapons", "damage", 0, 0},
		{weapons, "weapons", "recoil_q16", 0, 2049},
		{weapons, "weapons", "drag", 0, -0.1},
		{weapons, "weapons", "splash_radius_m", 0, 1},
		{maps, "", "maps", 0, []any{}},
		{maps, "", "default_map_id", 0, "missing"},
		{maps, "maps", "map_id", 1, "rotterdam_greybox"},
		{maps, "maps", "map_id", 1, ""},
		{maps, "maps", "slug", 1, "rotterdam_greybox"},
		{maps, "maps", "default_mode", 1, "missing"},
		{maps, "maps", "legacy_v1_path", 0, ""},
		{maps, "maps", "crc64_v1", 0, ""},
		{maps, "maps", "theme_id", 0, "bad theme"},
		{maps, "maps", "smap_v2_path", 1, "../elsewhere.simmap"},
		{maps, "maps", "metadata_json_path", 1, nil},
		{maps, "maps", "crc64_v2", 1, "xyz"},
		{maps, "maps", "crc64_v1", 0, "0x"},
		{maps, "maps", "flag_count", 0, 2},
		{"modes_catalog.json", "", "default_mode_id", 0, "missing"},
		{"modes_catalog.json", "modes", "starting_tickets", 0, 0},
		{"modes_catalog.json", "modes", "starting_tickets", 0, 2001},
		{"modes_catalog.json", "modes", "capture_radius_m", 0, 0},
		{"modes_catalog.json", "modes", "bleed_interval_ticks", 0, -1},
		{"modes_catalog.json", "modes", "respawn_ticks", 0, 0},
		{"modes_catalog.json", "modes", "redeploy_ticks", 0, 0},
		{"modes_catalog.json", "modes", "squad_size", 0, 0},
		{"modes_catalog.json", "modes", "squad_size", 0, 33},
		{"factions_catalog.json", "factions", "team_id", 1, 0},
		{"factions_catalog.json", "factions", "slug", 1, "blue"},
		{"factions_catalog.json", "factions", "uniform_rgb", 1, []int{1, 2}},
		{"factions_catalog.json", "factions", "uniform_rgb", 1, []int{-1, 0, 0}},
		{"factions_catalog.json", "factions", "accent_rgb", 1, []int{0, 256, 0}},
		{"factions_catalog.json", "factions", "signal_rgb", 1, []int{0, 0, 300}},
		{"factions_catalog.json", "factions", "default_weapon_id", 1, 5},
	} {
		t.Run(tc.file+"/"+tc.field, func(t *testing.T) {
			dir := fixture(t, true)
			editDocument(t, dir, tc.file, func(d map[string]any) {
				if tc.list != "" {
					d = d[tc.list].([]any)[tc.index].(map[string]any)
				}
				if tc.value == nil {
					delete(d, tc.field)
				} else {
					d[tc.field] = tc.value
				}
			})
			if c, err := LoadDir(dir); err == nil || c != nil || !strings.Contains(err.Error(), tc.file) {
				t.Fatalf("invalid %s=%v: %v", tc.field, tc.value, err)
			}
		})
	}
}

func TestWeaponCountLimit(t *testing.T) {
	// 补齐所有编号，确保第 65 条确实因为总数超限被拒绝。
	for _, count := range []int{64, 65} {
		dir := fixture(t, false)
		editDocument(t, dir, "weapons_catalog.json", func(d map[string]any) {
			items := d["weapons"].([]any)
			w := Default().Weapons()[0]
			for i := len(items); i < count; i++ {
				w.ID = int64(i)
				w.Slug = "test_" + strconv.Itoa(i)
				items = append(items, w)
			}
			d["weapons"] = items
		})
		c, err := LoadDir(dir)
		if count == 64 && (err != nil || !c.HasWeapon(63)) || count == 65 && err == nil {
			t.Fatalf("count=%d: %v", count, err)
		}
	}
}
