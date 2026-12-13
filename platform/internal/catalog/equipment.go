package catalog

import (
	"errors"
	"fmt"
	"os"
	"slices"
)

// 玩家每次选择一个道具，用编号保存。显示名称和简介可以随清单更新。
type GadgetEntry struct {
	ID        int64  `json:"id"`
	Slug      string `json:"slug"`
	NameZH    string `json:"name_zh"`
	NameEN    string `json:"name_en"`
	SummaryZH string `json:"summary_zh"`
	SummaryEN string `json:"summary_en"`
}

// 每种技能占一个二进制位。例如第 2 位的掩码是 4，与第 0 位的技能同时启用就保存 5。
type PerkEntry struct {
	Bit       int    `json:"bit"`
	Mask      int64  `json:"mask"`
	Slug      string `json:"slug"`
	NameZH    string `json:"name_zh"`
	NameEN    string `json:"name_en"`
	SummaryZH string `json:"summary_zh"`
	SummaryEN string `json:"summary_en"`
}

func (c *Catalog) Gadgets() []GadgetEntry  { return slices.Clone(c.gadgets) }
func (c *Catalog) Perks() []PerkEntry      { return slices.Clone(c.perks) }
func (c *Catalog) HasGadget(id int64) bool { return id >= 0 && id < int64(len(c.gadgets)) }

// 把清单允许的位全部去掉，如果还剩下任何一位，就说明玩家选中了不存在的技能。
func (c *Catalog) ValidPerkFlags(flags int64) bool {
	return flags >= 0 && flags&^c.perkMask == 0
}

func (c *Catalog) setPerks(perks []PerkEntry) {
	c.perks = perks
	c.perkMask = 0
	for _, p := range perks {
		c.perkMask |= p.Mask
	}
}

// 两份清单可以分别缺省。只有文件不存在才回退，文件损坏或编号冲突要指出具体原因。
func (c *Catalog) loadGadgets() error {
	const file = "gadgets_catalog.json"
	var doc struct {
		Format  string        `json:"format"`
		Gadgets []GadgetEntry `json:"gadgets"`
	}
	if err := readJSON(c.dir, file, &doc); errors.Is(err, os.ErrNotExist) {
		c.gadgets = defaultGadgets()
		return nil
	} else if err != nil {
		return err
	}
	if doc.Format != GadgetsFormat || len(doc.Gadgets) == 0 {
		return fmt.Errorf("%s: format 不正确或 gadgets 为空", file)
	}
	seen := make(map[string]bool)
	for i, g := range doc.Gadgets {
		if g.ID != int64(i) || !asciiID.MatchString(g.Slug) || seen[g.Slug] {
			return fmt.Errorf("%s: gadgets[%d] 编号应从 0 连续递增，slug 必须有效且唯一", file, i)
		}
		seen[g.Slug] = true
	}
	c.gadgets = doc.Gadgets
	return nil
}

func (c *Catalog) loadPerks() error {
	const file = "perks_catalog.json"
	var doc struct {
		Format string      `json:"format"`
		Perks  []PerkEntry `json:"perks"`
	}
	if err := readJSON(c.dir, file, &doc); errors.Is(err, os.ErrNotExist) {
		c.setPerks(defaultPerks())
		return nil
	} else if err != nil {
		return err
	}
	if doc.Format != PerksFormat || len(doc.Perks) == 0 {
		return fmt.Errorf("%s: format 不正确或 perks 为空", file)
	}
	seen := make(map[string]bool)
	var used int64
	for i, p := range doc.Perks {
		// 配装在数据库里保存为有符号的 64 位整数。最高位表示正负，不能用作技能位。
		if p.Bit < 0 || p.Bit >= 63 || p.Mask != int64(1)<<p.Bit || used&p.Mask != 0 {
			return fmt.Errorf("%s: perks[%d] 的技能位重复、越界或与掩码不符", file, i)
		}
		if !asciiID.MatchString(p.Slug) || seen[p.Slug] {
			return fmt.Errorf("%s: perks[%d].slug 无效或重复", file, i)
		}
		used |= p.Mask
		seen[p.Slug] = true
	}
	c.setPerks(doc.Perks)
	return nil
}
