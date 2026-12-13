package catalog

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// 没有可选文件时，内置目录和只含地图、武器的旧目录必须提供同一套默认配装和匹配规则。
func TestLegacyModeAndEquipment(t *testing.T) {
	dir := fixture(t, false)
	cat, err := LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	for _, c := range []*Catalog{Default(), cat} {
		mode, ok := c.Mode("conquest_standard")
		if !ok || !c.HasMode(mode.ID) || mode.ID != c.DefaultModeID() || mode.SquadSize != 4 ||
			mode.StartingTickets != 200 || c.HasMode("missing") || c.HasMode("") {
			t.Fatalf("默认模式异常：%+v", mode)
		}
		if len(c.Gadgets()) != 4 || len(c.Perks()) != 4 || c.HasGadget(-1) || c.HasGadget(4) {
			t.Fatal("默认道具或技能范围异常")
		}
		for i, slug := range []string{"medkit", "ammo_crate", "frag_grenade", "smoke_grenade"} {
			g := c.Gadgets()[i]
			if g.ID != int64(i) || g.Slug != slug || !c.HasGadget(g.ID) || g.NameZH == "" || g.NameEN == "" {
				t.Fatalf("默认道具异常：%+v", g)
			}
		}
		for i, slug := range []string{"fast_reload", "flak_armor", "quick_regen", "sprint_boost"} {
			p := c.Perks()[i]
			if p.Bit != i || p.Mask != 1<<i || p.Slug != slug || p.NameZH == "" || p.NameEN == "" {
				t.Fatalf("默认技能异常：%+v", p)
			}
		}
		for flags := int64(-1); flags <= 16; flags++ {
			if c.ValidPerkFlags(flags) != (flags >= 0 && flags <= 15) {
				t.Errorf("技能组合 %d 的校验结果有误", flags)
			}
		}
	}
	editDocument(t, dir, "maps_manifest.json", func(doc map[string]any) {
		doc["maps"].([]any)[0].(map[string]any)["default_mode"] = "unknown"
	})
	if _, err := LoadDir(dir); err == nil {
		t.Fatal("缺少模式清单时，不能接受不认识的模式")
	}
}

// 用两种模式验证查找依据是编号；每张地图的默认模式可以与全局默认值不同。
func TestModeLookupAndDuplicates(t *testing.T) {
	dir := fixture(t, true)
	extra := standardMode()
	extra.ID = "practice"
	extra.Slug = "drill"
	extra.StartingTickets = 2000
	editDocument(t, dir, "modes_catalog.json", func(doc map[string]any) {
		modes := doc["modes"].([]any)
		modes[0].(map[string]any)["slug"] = "standard"
		doc["modes"] = append(modes, extra)
	})
	editDocument(t, dir, "maps_manifest.json", func(doc map[string]any) {
		doc["maps"].([]any)[1].(map[string]any)["default_mode"] = extra.ID
	})
	c, err := LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if got, ok := c.Mode(extra.ID); !ok || got != extra || c.HasMode(extra.Slug) || c.DefaultModeID() != standardModeID {
		t.Fatalf("模式查找异常：%+v", got)
	}
	for _, field := range []string{"slug", "id"} {
		editDocument(t, dir, "modes_catalog.json", func(doc map[string]any) {
			modes := doc["modes"].([]any)
			duplicate := extra
			if field == "id" {
				duplicate.ID = standardModeID
			} else {
				duplicate.Slug = "standard"
			}
			modes[1] = duplicate
		})
		if _, err := LoadDir(dir); err == nil || !strings.Contains(err.Error(), "modes_catalog.json") {
			t.Fatalf("未发现重复的 %s：%v", field, err)
		}
	}
}

// 临时写入与内置版本不同的清单，确保测试真的走了读文件的路径。
func writeCatalog(t *testing.T, dir, file string, doc any) {
	t.Helper()
	data, err := json.Marshal(doc)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, file), data, 0600); err != nil {
		t.Fatal(err)
	}
}

func TestCustomEquipment(t *testing.T) {
	dir := fixture(t, true)
	gadgets := append(defaultGadgets(), GadgetEntry{ID: 4, Slug: "extra"})
	writeCatalog(t, dir, "gadgets_catalog.json", map[string]any{"format": GadgetsFormat, "gadgets": gadgets})
	c, err := LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if !c.HasGadget(4) || c.HasGadget(5) || !c.ValidPerkFlags(15) {
		t.Fatal("只更新道具清单时仍应保留默认技能")
	}
	// 只启用第 0、2 位。掩码 2 比 5 小，但选中了不存在的第 1 位，也必须报错。
	perks := []PerkEntry{defaultPerks()[0], defaultPerks()[2]}
	writeCatalog(t, dir, "perks_catalog.json", map[string]any{"format": PerksFormat, "perks": perks})
	c, err = LoadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(c.Perks()) != 2 || !c.ValidPerkFlags(0) || !c.ValidPerkFlags(5) || c.ValidPerkFlags(2) || c.ValidPerkFlags(8) {
		t.Fatal("未按清单中的技能位校验")
	}
	c.Gadgets()[4].Slug = "changed"
	c.Perks()[1].Mask = 0
	if c.Gadgets()[4].Slug != "extra" || c.Perks()[1].Mask != 4 {
		t.Fatal("调用者可以改写目录内的数据")
	}
}

// 错误文件不能被默认值悄悄覆盖，错误提示还要给出该修复的文件名。
func TestRejectInvalidEquipment(t *testing.T) {
	for _, tc := range []struct {
		list, field string
		value       any
	}{
		{"gadgets", "format", "v2"},
		{"gadgets", "id", 0},
		{"gadgets", "id", 2},
		{"gadgets", "slug", "medkit"},
		{"gadgets", "name_zh", nil},
		{"perks", "format", "v2"},
		{"perks", "bit", -1},
		{"perks", "bit", 63},
		{"perks", "mask", 3},
		{"perks", "slug", "fast_reload"},
		{"perks", "bit", 0},
	} {
		t.Run(tc.list+"/"+tc.field, func(t *testing.T) {
			dir := fixture(t, false)
			file := tc.list + "_catalog.json"
			if tc.list == "gadgets" {
				writeCatalog(t, dir, file, map[string]any{"format": GadgetsFormat, "gadgets": defaultGadgets()})
			} else {
				writeCatalog(t, dir, file, map[string]any{"format": PerksFormat, "perks": defaultPerks()})
			}
			editDocument(t, dir, file, func(doc map[string]any) {
				if tc.field == "format" {
					doc["format"] = tc.value
					return
				}
				item := doc[tc.list].([]any)[1].(map[string]any)
				item[tc.field] = tc.value
				if tc.field == "bit" && tc.value == 0 {
					item["mask"] = 1
				}
			})
			if c, err := LoadDir(dir); c != nil || err == nil || !strings.Contains(err.Error(), file) {
				t.Fatalf("未发现错误的 %s=%v：%v", tc.field, tc.value, err)
			}
		})
	}
}
