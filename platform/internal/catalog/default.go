package catalog

const standardModeID = "conquest_standard"

// 当年没有模式文件时也能玩标准征服。这里的时间单位是模拟步，每秒 60 步。
func standardMode() ModeEntry {
	return ModeEntry{
		ID: standardModeID, NameZH: "标准征服", NameEN: "Standard Conquest",
		StartingTickets: 200, CaptureRadiusM: 6, BleedIntervalTicks: 60,
		RespawnTicks: 180, RedeployTicks: 60, SquadSize: 4,
	}
}

// 每次返回新的列表，避免一份目录的修改影响其他目录。编号与客户端使用的默认编号一致。
func defaultGadgets() []GadgetEntry {
	return []GadgetEntry{
		{0, "medkit", "医疗包", "Medkit", "恢复生命值。", "Restore health."},
		{1, "ammo_crate", "弹药箱", "Ammo Crate", "补充弹药。", "Resupply ammunition."},
		{2, "frag_grenade", "破片手雷", "Frag Grenade", "对范围内的目标造成伤害。", "Deal damage in an area."},
		{3, "smoke_grenade", "烟雾弹", "Smoke Grenade", "释放烟雾遮挡视线。", "Block sight with smoke."},
	}
}

func defaultPerks() []PerkEntry {
	return []PerkEntry{
		{0, 1, "fast_reload", "快速换弹", "Fast Reload", "缩短换弹时间。", "Reduce reload time."},
		{1, 2, "flak_armor", "防爆护甲", "Flak Armor", "减轻爆炸伤害。", "Reduce explosive damage."},
		{2, 4, "quick_regen", "快速恢复", "Quick Regen", "加快生命值恢复。", "Recover health faster."},
		{3, 8, "sprint_boost", "疾行突击", "Sprint Boost", "提高冲刺速度。", "Increase sprint speed."},
	}
}

// Default 不读磁盘。老客户端和独服可以继续用原来的四个编号，即使还没有烘焙新清单。
func Default() *Catalog {
	c := &Catalog{}
	c.weapons.Weapons = []WeaponEntry{
		{
			ID: 0, Slug: "assault_rifle", Category: "rifle",
			NameZH: "突击步枪", NameEN: "Assault Rifle", ShortZH: "步枪", ShortEN: "AR",
			SummaryZH: "每分钟 600 发 / 伤害 34", SummaryEN: "600 RPM / 34 DMG",
			MuzzleSpeedMPS: 650, Ammo: 30, Damage: 34, FireIntervalHalfTicks: 12, RecoilQ16: 90,
			ReloadTicks: 120, RaiseTicks: 8, RPMDisplay: 600, Drag: 0.08, HeadshotMultiplier: 2, LimbMultiplier: 0.75,
			Automatic: true, VisualArchetype: "assault_rifle", AudioProfile: "rifle_standard",
		},
		{
			ID: 1, Slug: "bolt_sniper", Category: "sniper",
			NameZH: "拉栓狙击枪", NameEN: "Bolt-Action Sniper Rifle", ShortZH: "狙击", ShortEN: "SNIPER",
			SummaryZH: "每分钟 50 发 / 伤害 80", SummaryEN: "50 RPM / 80 DMG",
			MuzzleSpeedMPS: 880, Ammo: 5, Damage: 80, FireIntervalHalfTicks: 144, RecoilQ16: 240,
			ReloadTicks: 150, RaiseTicks: 8, RPMDisplay: 50, Drag: 0.08, HeadshotMultiplier: 2, LimbMultiplier: 0.75,
			VisualArchetype: "bolt_sniper", AudioProfile: "sniper_bolt",
		},
		{
			ID: 2, Slug: "submachine_gun", Category: "smg",
			NameZH: "冲锋枪", NameEN: "Submachine Gun", ShortZH: "冲锋枪", ShortEN: "SMG",
			SummaryZH: "每分钟 800 发 / 伤害 25", SummaryEN: "800 RPM / 25 DMG",
			MuzzleSpeedMPS: 420, Ammo: 32, Damage: 25, FireIntervalHalfTicks: 9, RecoilQ16: 55,
			ReloadTicks: 105, RaiseTicks: 8, RPMDisplay: 800, Drag: 0.08, HeadshotMultiplier: 2, LimbMultiplier: 0.75,
			Automatic: true, VisualArchetype: "submachine_gun", AudioProfile: "smg_standard",
		},
		{
			ID: 3, Slug: "rocket_launcher", Category: "launcher",
			NameZH: "火箭筒", NameEN: "Rocket Launcher", ShortZH: "火箭筒", ShortEN: "ROCKET",
			SummaryZH: "每分钟 80 发 / 伤害 60", SummaryEN: "80 RPM / 60 DMG",
			MuzzleSpeedMPS: 85, Ammo: 4, Damage: 60, FireIntervalHalfTicks: 90, RecoilQ16: 160,
			ReloadTicks: 180, RaiseTicks: 8, RPMDisplay: 80, Drag: 0.02, HeadshotMultiplier: 2, LimbMultiplier: 0.75,
			Explosive: true, CanBreach: true, SplashRadiusM: 3, VisualArchetype: "rocket_launcher", AudioProfile: "launcher_rocket",
		},
	}

	// 只填已有的 v1 地图信息。没有外部武器包和 v2 文件时，不给它们编造校验值。
	const id = "rotterdam_greybox"
	c.maps.DefaultMapID = id
	c.mapIndex = map[string]int{id: 0}
	c.maps.Maps = []MapEntry{{
		MapID: id, NameZH: "鹿特丹港区", NameEN: "Rotterdam Harbor",
		DescriptionZH: "运河两岸与三座桥梁交汇的城区征服战场", DescriptionEN: "Urban canal conquest sector across three bridges",
		ThemeID: "rotterdam_harbor", DefaultMode: standardModeID,
		LegacyV1Path: id + ".simmap", CRC64V1: "1220a8a3b0313eac", MetadataJSONPath: id + ".json",
		StaticCount: 17, BuildingCount: 4, FlagCount: 3,
		Flags: []FlagSummary{
			{Name: "A", CenterSimM: [3]float64{-11.5, 0, -10.5}, RadiusM: 6},
			{Name: "B", CenterSimM: [3]float64{0, 0, 0}, RadiusM: 6},
			{Name: "C", CenterSimM: [3]float64{14.5, 0, 12}, RadiusM: 6},
		},
		Spawns: []SpawnSummary{
			{Team: 0, CenterSimM: [3]float64{-26, 0, -32}, HalfExtentSimM: [3]float64{4.5, 1, 3.5}},
			{Team: 1, CenterSimM: [3]float64{26, 0, 32}, HalfExtentSimM: [3]float64{4.5, 1, 3.5}},
		},
	}}
	// 旧版没有可选清单。显式使用空切片，让 JSON 输出 []，方便客户端直接遍历。
	c.modes.DefaultModeID = c.maps.Maps[0].DefaultMode
	c.modes.Modes = []ModeEntry{}
	c.factions.Factions = []FactionEntry{}
	c.gadgets = defaultGadgets()
	c.setPerks(defaultPerks())
	return c
}
