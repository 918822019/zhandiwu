#!/usr/bin/env python3
"""用真实命令行打包并比较结果。所有会改动的文件都放在 CTest 指定的临时目录里。"""
import json
import math
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


def read(path):
    return json.loads(path.read_text(encoding="utf-8"))


def snapshot(directory):
    # 一起比较相对路径和文件内容，可以发现漏写、多写或只改了一个字节的情况。
    return {p.relative_to(directory).as_posix(): p.read_bytes()
            for p in directory.rglob("*") if p.is_file()}


def verify(directory):
    script = Path(__file__).with_name("validate_cooked_assets.py")
    subprocess.run([sys.executable, script, directory], check=True)


def check_expansion(out):
    # 单独核对本次新增的内容。这里只要求约定的记录存在，后面仍可追加新编号。
    weapons = read(out / "weapons_catalog.json")["weapons"]
    fields = ("id", "slug", "category", "rpm_display", "fire_interval_half_ticks", "muzzle_speed_mps",
              "ammo", "damage", "recoil_q16", "reload_ticks", "raise_ticks", "drag", "headshot_multiplier",
              "limb_multiplier", "automatic", "explosive", "can_breach", "splash_radius_m",
              "visual_archetype", "audio_profile")
    expected = [
        (5, "dmr_marksman", "dmr", 260, 28, 780, 15, 52, 155, 135, 9, 0.06, 2.2, 0.8,
         False, False, False, 0, "bolt_sniper", "sniper_bolt"),
        (6, "carbine_cqb", "carbine", 720, 10, 560, 28, 29, 72, 108, 6, 0.08, 2, 0.75,
         True, False, False, 0, "assault_rifle", "rifle_standard"),
        (7, "trench_shotgun", "shotgun", 85, 84, 420, 6, 88, 210, 140, 6, 0.12, 1.6, 0.85,
         False, False, False, 0, "assault_rifle", "launcher_rocket"),
    ]
    if [tuple(row[key] for key in fields) for row in weapons[5:8]] != expected:
        raise RuntimeError("incorrect new SWEP records")
    labels = ("name_zh", "name_en", "short_zh", "short_en", "summary_zh", "summary_en")
    if tuple(weapons[7][key] for key in labels) != (
            "战壕霰弹枪", "Trench Shotgun", "霰弹", "SG", "近战泵动重击 / 伤害 88", "85 RPM / 88 DMG CQB"):
        raise RuntimeError("incorrect Trench Shotgun labels")
    modes = read(out / "modes_catalog.json")["modes"]
    mode = next(m for m in modes if m["id"] == "conquest_hardcore")
    if len(modes) < 3 or [mode[key] for key in ("starting_tickets", "capture_radius_m", "bleed_interval_ticks",
            "respawn_ticks", "redeploy_ticks", "squad_size", "friendly_fire")] != [150, 6, 45, 180, 60, 4, True]:
        raise RuntimeError("unexpected hardcore mode")

    manifest = read(out / "maps_manifest.json")
    entries = manifest["maps"]
    if (manifest["default_map_id"] != "rotterdam_greybox" or
            [m["map_id"] for m in entries[:4]] !=
            ["rotterdam_greybox", "proving_ground", "dockyard_depot", "trench_outpost"]):
        raise RuntimeError("missing map, changed order or incorrect default")
    # 仓库里的旧地图仅用作只读对照。新烘焙的鹿特丹必须已把第 8 号出生点移出矮墙。
    if entries[0]["crc64_v2"] != "237afe2fa043f232":
        raise RuntimeError("unexpected Rotterdam v2 payload after spawn correction")
    if entries[3]["name_zh"] != "战壕前哨" or entries[3]["name_en"] != "Trench Outpost":
        raise RuntimeError("incorrect Trench Outpost names")
    check_layout(out, entries[2], "ABCDE", 4)
    check_layout(out, entries[3], "ABCD", 3)


def check_layout(out, entry, flags, buildings):
    key = entry["map_id"]
    meta = read(out / entry["metadata_json_path"])
    if (entry["theme_id"] != "training_range" or entry["legacy_v1_path"] or
            entry["default_mode"] != "conquest_standard" or
            [f["name"] for f in entry["flags"]] != list(flags) or entry["building_count"] != buildings or
            sorted(z["team"] for z in entry["spawns"]) != [0, 1]):
        raise RuntimeError(f"unexpected layout in {key}")
    fixed = meta["static_geometry"]
    pieces = [p for building in meta["buildings"] for p in building["pieces"]]
    if not any(g.get("rotation_z_degrees") for g in fixed) or not any(len(g["vertices_sim_m"]) == 6 for g in fixed):
        raise RuntimeError(f"{key} missing tilted cover or ramps")
    if key == "trench_outpost":
        heights = [list(zip(*g["vertices_sim_m"]))[1] for g in fixed]
        if sum(0.84999 <= max(ys) - min(ys) <= 0.95001 for ys in heights) < 2:
            raise RuntimeError("missing vaultable trench walls")
        if meta["summary"]["rotated_box_count"] < 2 or meta["summary"]["max_support_depth"] < 2:
            raise RuntimeError("missing tilted barriers or multi-level bunkers")

    # 两张图的地面都在 0 米。角色站在己方区域，脚底高 10 厘米，彼此间距至少两个半径。
    points = meta["local_spawns"]
    if [p["team"] for p in points] != [0, 1] * 8:
        raise RuntimeError(f"expected 16 alternating spawns in {key}")
    for i, point in enumerate(points):
        pos = point["pos_sim_m"]
        zone = next(z for z in entry["spawns"] if z["team"] == point["team"])
        if (not math.isclose(pos[1], 0.1, abs_tol=1e-6) or
                any(abs(a - b) > h for a, b, h in zip(pos, zone["center_sim_m"], zone["half_extent_sim_m"])) or
                any(math.dist(pos, p["pos_sim_m"]) < 0.7 for p in points[:i])):
            raise RuntimeError(f"unsafe spawn {i} in {key}")
        for item in fixed + pieces:
            if all(max(axis) > v - below and min(axis) < v + above
                   for axis, v, below, above in zip(zip(*item["vertices_sim_m"]), pos,
                                                    (0.35, 0, 0.35), (0.35, 1.8, 0.35))):
                raise RuntimeError(f"spawn {i} intersects {item['name']}")


def determinism(exe, source, tmp):
    out = tmp / "content_only"
    command = [exe, "--content", source, "--out", out]
    subprocess.run(command, check=True)
    first = snapshot(out)
    maps = read(source / "maps/index.json")
    expected = {"maps_manifest.json", "weapons.simwep", "weapons_catalog.json",
                "modes_catalog.json", "factions_catalog.json", "bf_tactical.simanim",
                "gadgets_catalog.json", "perks_catalog.json"}
    expected.update(f"maps/{key}.{ext}" for key in maps["maps"] for ext in ("json", "simmap"))
    if set(first) != expected:
        raise RuntimeError(f"unexpected or missing files: {set(first) ^ expected}")
    subprocess.run(command, check=True)
    if first != snapshot(out):
        raise RuntimeError("successive bakes differ")
    verify(out)
    check_expansion(out)

    # 成品内部相互吻合还不够，中文、编号顺序和各项参数也必须来自源文件。
    for group in ("weapons", "modes"):
        files = read(source / group / "index.json")[group]
        rows = read(out / f"{group}_catalog.json")[group]
        if rows != [read(source / group / name) for name in files]:
            raise RuntimeError(f"{group} catalog differs from source")
    for group in ("factions", "gadgets", "perks"):
        catalog = read(out / f"{group}_catalog.json")
        if (catalog["format"] != f"{group.upper()}_CATALOG v1" or
                catalog[group] != read(source / group / f"{group}.json")[group]):
            raise RuntimeError(f"{group} differ from source")
    entries = read(out / "maps_manifest.json")["maps"]
    if [entry["map_id"] for entry in entries] != maps["maps"] or any(entry["crc64_v1"] for entry in entries):
        raise RuntimeError("map order changed or legacy CRC fabricated")

    # 旧用法也要实测。先在另一个空目录生成四个旧文件，然后叠加内容包。
    mixed = tmp / "mixed"
    scene = Path(__file__).parent / "assets/rotterdam_greybox.scene"
    subprocess.run([exe, scene, mixed], check=True)
    verify(mixed)
    legacy = snapshot(mixed)
    times = {name: (mixed / name).stat().st_mtime_ns for name in legacy}
    subprocess.run([exe, "--content", source, "--out", mixed], check=True)
    combined = snapshot(mixed)
    for name, data in legacy.items():
        if combined[name] != data or (mixed / name).stat().st_mtime_ns != times[name]:
            raise RuntimeError(f"legacy file touched: {name}")
    for name, data in first.items():
        if name != "maps_manifest.json" and combined[name] != data:
            raise RuntimeError(f"legacy files changed the bake: {name}")
    manifest = read(mixed / "maps_manifest.json")
    rotterdam = next(m for m in manifest["maps"] if m["map_id"] == "rotterdam_greybox")
    if rotterdam["crc64_v1"] != "1220a8a3b0313eac":
        raise RuntimeError("invalid Rotterdam v1 CRC")
    verify(mixed)
    # 用临时标记证明默认会保留自定义动画，显式刷新后只有七动作包恢复成标准内容。
    anim = mixed / "bf_tactical.simanim"
    anim.write_bytes(b"custom")
    command = [exe, "--content", source, "--out", mixed]
    subprocess.run(command, check=True)
    if anim.read_bytes() != b"custom":
        raise RuntimeError("content mode replaced a custom animation")
    subprocess.run(command + ["--with-anim"], check=True)
    if snapshot(mixed) != combined or any((mixed / name).stat().st_mtime_ns != times[name]
                                         for name in legacy if name != anim.name):
        raise RuntimeError("unexpected --with-anim output")
    print(f"PASS: {len(first)} reproducible outputs, all four legacy files untouched")


def options(exe, source, tmp):
    out = tmp / "options"
    command = [exe, "--content", source, "--out", out]

    def bake(*extra):
        result = subprocess.run(command + list(extra), stdout=subprocess.PIPE, check=True)
        return result.stdout.decode("utf-8", errors="replace")

    # 对照实际文件大小和审阅数据，防止统计表漏掉构件或把此前已有的动画算成本次产物。
    def check_stats(report, writes_anim):
        assets = snapshot(out)
        total = sum(len(data) for path, data in assets.items()
                    if path.endswith((".simmap", ".simwep")) or (writes_anim and path.endswith(".simanim")))
        footer = re.search(r"total_binary_bytes=(\d+)\s+elapsed_ms=(\S+)", report)
        if (not footer or int(footer[1]) != total or not math.isfinite(float(footer[2])) or float(footer[2]) < 0):
            raise RuntimeError(f"incorrect --stats totals, expected {total} bytes: {report}")
        rows = [line.split() for line in report.splitlines()]
        for entry in read(out / "maps_manifest.json")["maps"]:
            key = entry["map_id"]
            meta = read(out / entry["metadata_json_path"])
            summary = meta["summary"]
            sizes = [hi - lo for lo, hi in zip(summary["bounds_min_m"], summary["bounds_max_m"])]
            counts = [len(meta[group]) for group in ("static_geometry", "buildings", "flags", "spawns", "local_spawns")]
            counts.extend((summary["max_support_depth"], len(assets[entry["smap_v2_path"]])))
            matches = [row for row in rows if row and row[0] == key]
            if len(matches) != 1 or list(map(int, matches[0][2:])) != counts:
                raise RuntimeError(f"incorrect --stats counts for {key}: {report}")
            dimensions = [float(value) for value in matches[0][1].split("x")]
            if len(dimensions) != 3 or any(not math.isclose(a, b, abs_tol=0.00501) for a, b in zip(dimensions, sizes)):
                raise RuntimeError(f"incorrect --stats bounds for {key}: {report}")

    if "elapsed_ms=" in bake():
        raise RuntimeError("unexpected statistics without --stats")
    pretty = snapshot(out)
    check_stats(bake("--stats"), False)
    if snapshot(out) != pretty:
        raise RuntimeError("--stats changed the generated assets")

    # 所有 JSON 都要缩小，解析后的值不能变。地图、动画和装备的二进制必须逐字节一致。
    check_stats(bake("--minify-json", "--with-anim", "--stats"), True)
    compact = snapshot(out)
    if pretty.keys() != compact.keys():
        raise RuntimeError("--minify-json changed the file list")
    for path, before in pretty.items():
        after = compact[path]
        if path.endswith(".json"):
            if len(after) >= len(before) or len(after.splitlines()) != 1 or json.loads(after) != json.loads(before):
                raise RuntimeError(f"invalid compact JSON: {path}")
        elif before != after:
            raise RuntimeError(f"binary changed in compact mode: {path}")
    verify(out)
    bake("--minify-json")
    if snapshot(out) != compact:
        raise RuntimeError("successive compact bakes differ")
    bad = subprocess.run(command + ["--stats", "--unknown"], capture_output=True)
    if bad.returncode != 2 or snapshot(out) != compact:
        raise RuntimeError("unknown option accepted or output modified")
    print("PASS: --stats matches files, --minify-json preserves values and binary assets")


def extensions(exe, source, tmp):
    # 测试使用源目录的副本，确保不会把示例带进正式清单。
    copy = tmp / "source"
    out = tmp / "extended"
    shutil.copytree(source, copy)

    def write(path, obj):
        path.write_text(json.dumps(obj, ensure_ascii=False), encoding="utf-8")

    weapons = copy / "weapons"
    maps = copy / "maps"
    # 只保留旧索引中的五条记录和两张地图，旧内容目录可以完全没有道具和技能。
    old = tmp / "old_source"
    for folder in ("weapons", "maps", "modes", "factions"):
        shutil.copytree(copy / folder, old / folder)
    for group, count in (("weapons", 5), ("maps", 2), ("modes", 2)):
        file = old / group / "index.json"
        index = read(file)
        index[group] = index[group][:count]
        write(file, index)
    old_out = tmp / "old_cooked"
    subprocess.run([exe, "--content", old, "--out", old_out], check=True)
    verify(old_out)
    if any((old_out / f"{group}_catalog.json").exists() for group in ("gadgets", "perks")):
        raise RuntimeError("fabricated optional catalogs")

    index = read(weapons / "index.json")
    extra = read(weapons / "04_lmg_support.json")
    number = len(index["weapons"])
    extra.update(id=number, slug="test_variant", name_zh="测试条目")
    filename = f"{number:02d}_test_variant.json"
    write(weapons / filename, extra)
    index["weapons"].append(filename)
    write(weapons / "index.json", index)

    index = read(maps / "index.json")
    new_map = maps / "test_quay"
    shutil.copytree(maps / "proving_ground", new_map)
    description = read(new_map / "map.json")
    description.update(map_id=new_map.name, name_zh="测试码头", default_mode="conquest_blitz")
    write(new_map / "map.json", description)
    index["maps"].append(new_map.name)
    write(maps / "index.json", index)

    # 船坞第 0 号出生点在 UE 的 (-4400, -200, 10) 厘米处。两个方向各让开 30 厘米，
    # 墙角到轴心实际约 42 厘米。头顶平板也恰好够高，两种情况都不应该误报。
    with (maps / "dockyard_depot/geometry.scene").open("a", encoding="utf-8") as scene:
        scene.write("\nbox corner -4360 -160 100 10 10 100\nbox canopy -4400 -200 200 25 25 10\n")

    subprocess.run([exe, "--content", copy, "--out", out], check=True)
    verify(out)
    if read(out / "weapons_catalog.json")["weapons"][-1] != extra:
        raise RuntimeError("new weapon missing or changed")
    entry = read(out / "maps_manifest.json")["maps"][-1]
    if any(entry[key] != description[key] for key in ("map_id", "name_zh", "default_mode")):
        raise RuntimeError("new map missing or changed")
    # 一直填到编号 63，防止把新增上限误写成当前样本数。
    weapon_index = read(weapons / "index.json")
    for i in range(len(weapon_index["weapons"]), 64):
        filename = f"{i:02d}_variant.json"
        write(weapons / filename, dict(extra, id=i, slug=f"variant_{i}"))
        weapon_index["weapons"].append(filename)
    write(weapons / "index.json", weapon_index)

    # 每张小图只用一道斜坡作地面。坡顶高 1 米，正中间高 0.5 米，能检查是否算了真实坡面。
    for n in range(1, 9):
        key = f"ramp_{n}"
        folder = maps / key
        folder.mkdir()
        index["maps"].append(key)
        write(folder / "map.json", dict(description, map_id=key,
              local_spawns_sim_m=[{"team": 0, "pos_sim_m": [0, 0.6, 0]}]))
        scene = ["wedge deck 0 0 50 200 3000 50 +x"]
        scene.extend(f"flag {i} 0 {i * 400} 50 150" for i in range(n))
        (folder / "geometry.scene").write_text("\n".join(scene), encoding="utf-8")
    write(maps / "index.json", index)
    subprocess.run([exe, "--content", copy, "--out", out], check=True)
    verify(out)
    if (len(read(out / "weapons_catalog.json")["weapons"]) != 64 or
            [m["flag_count"] for m in read(out / "maps_manifest.json")["maps"][-8:]] != list(range(1, 9))):
        raise RuntimeError("extended index truncated")
    print("PASS: legacy source, extended indexes, 64 SWEP entries and 1..8 flags")


def invalid_sources(exe, source, tmp):
    copy = tmp / "source"
    out = tmp / "out"
    shutil.copytree(source, copy)
    command = [exe, "--content", copy, "--out", out]

    # 每次只改一项，要求程序准确报错，并且没有往空目录写入任何文件。
    def reject(filename, path, value, reason):
        file = copy / filename
        obj = read(file)
        item = obj
        for part in path[:-1]:
            item = item[part]
        item[path[-1]] = value
        file.write_text(json.dumps(obj), encoding="utf-8")
        result = subprocess.run(command, capture_output=True)
        shutil.copyfile(source / filename, file)
        if result.returncode != 1 or reason.encode() not in result.stderr or snapshot(out):
            raise RuntimeError(f"unexpected result for {filename} {path}: {result.stderr!r}")

    weapon = "weapons/00_assault_rifle.json"
    reject(weapon, ["id"], 1, "id must equal index")
    reject(weapon, ["damage"], 35, "incompatible frozen entry")
    for field, value in (("raise_ticks", 9), ("rpm_display", 601), ("headshot_multiplier", 2.1),
                         ("limb_multiplier", 0.8)):
        reject(weapon, [field], value, "incompatible frozen entry")
    reject("weapons/04_lmg_support.json", ["raise_ticks"], 7, "incompatible frozen entry")
    reject("weapons/06_carbine_cqb.json", ["slug"], "dmr_marksman", "duplicate slug")
    reject("weapons/index.json", ["weapons"], ["test.json"] * 4, "expected 5..64")
    reject("weapons/index.json", ["weapons"], ["test.json"] * 65, "expected 5..64")
    reject(weapon, ["ammo"], 251, "out of range")
    reject(weapon, ["reload_ticks"], 1.5, "wrong JSON type")
    reject(weapon, ["automatic"], 1, "wrong JSON type")
    reject(weapon, ["splash_radius_m"], 1, "non-explosive")
    reject(weapon, ["slug"], "a" * 24, "invalid slug")
    reject("weapons/index.json", ["weapons", 0], "../stray.json", "invalid weapons")
    reject("modes/index.json", ["default_mode_id"], "absent", "unknown default_mode_id")
    reject("modes/conquest_blitz.json", ["bleed_interval_ticks"], 0, "out of range")
    reject("factions/factions.json", ["factions", 1, "team_id"], 0, "duplicate team_id")
    reject("factions/factions.json", ["factions", 1, "accent_rgb", 0], 256, "out of range")
    reject("factions/factions.json", ["factions", 0, "default_weapon_id"], 64, "out of range")
    reject("gadgets/gadgets.json", ["gadgets", 1, "id"], 0, "invalid id")
    reject("gadgets/gadgets.json", ["gadgets", 0, "slug"], "medbag", "invalid id or slug")
    reject("gadgets/gadgets.json", ["gadgets", 0, "summary_en"], " ", "empty or invalid")
    reject("perks/perks.json", ["perks", 2, "bit"], True, "wrong JSON type")
    reject("perks/perks.json", ["perks", 3, "mask"], 3, "invalid mask")
    reject("perks/perks.json", ["perks", 0, "name_zh"], "错误名称", "invalid name")
    reject("perks/perks.json", ["perks"], [], "wrong entry count")
    reject("maps/index.json", ["maps"], ["rotterdam_greybox"], "at least 2 maps")
    reject("maps/index.json", ["default_map_id"], "absent", "unknown default_map_id")
    reject("maps/rotterdam_greybox/map.json", ["legacy_v1_path"], "", "legacy_v1_path")
    reject("maps/proving_ground/map.json", ["default_mode"], "absent", "unknown default_mode")
    reject("maps/proving_ground/map.json", ["local_spawns_sim_m", 0, "team"], 2, "out of range")
    reject("maps/rotterdam_greybox/map.json", ["local_spawns_sim_m", 8, "pos_sim_m"],
           [-8, 0.1, -12], "local spawn 8 blocked by cover_A_2")
    # 末尾出生点的中心线避开了墙和柱，半径 35 厘米的角色却会碰到它们。第三例脚底埋入地面 1 厘米。
    for position, obstacle in (([-13.8, 0.1, -14.3], "cover_A_0"), ([-26.3, 0.1, -23.35], "west_column_0"),
                               ([6, 0, 14], "east_bank")):
        reject("maps/rotterdam_greybox/map.json", ["local_spawns_sim_m", -1, "pos_sim_m"],
               position, f"local spawn 15 blocked by {obstacle}")
    dock = "maps/dockyard_depot"
    reject(f"{dock}/map.json", ["local_spawns_sim_m", 0, "pos_sim_m"],
           [7.64, 0.1, -21], "local spawn 0 blocked by nw_tipped_cargo")
    reject(f"{dock}/map.json", ["local_spawns_sim_m", 0, "pos_sim_m"], [0, 90, 0], "no ground support")
    reject(f"{dock}/map.json", ["local_spawns_sim_m", 0, "pos_sim_m"], [20000, 0.1, 0], "no ground support")
    # 用最小场景验证通用规则。每次都要求在写出首份文件前发现问题。
    scene = copy / dock / "geometry.scene"
    floor = "box floor 0 0 -50 20000 20000 50\n"
    for lines, reason in [
            ("", "1..8 flags"),
            ("flag A 0 0 0 100\nflag A 200 0 0 100", "duplicate flag"),
            ("flag A 0 0 50 100", "no ground support"),
            ("flag A 0 0 0 100\nbox wall 0 0 100 50 50 100", "blocked by wall"),
            ("flag A 0 0 0 100\nbox canopy -4400 -200 199 25 25 10", "local spawn 0 blocked by canopy"),
            ("flag A 0 0 0 100\nbuilding b 0\npiece pillar 500 0 50 25 25 50\n"
             "piece floating 900 0 150 25 25 50\nend", "unsupported pieces")]:
        scene.write_text(floor + lines + "\n", encoding="utf-8")
        result = subprocess.run(command, capture_output=True)
        if result.returncode != 1 or reason.encode() not in result.stderr or snapshot(out):
            raise RuntimeError(f"unexpected scene result: {result.stderr!r}")
    shutil.copyfile(source / dock / "geometry.scene", scene)
    # 最后让同一份副本正常通过，排除运行环境或复制步骤有误。
    subprocess.run(command, check=True)
    print("PASS: invalid sources rejected before writing")


if __name__ == "__main__":
    case, executable, content, work = sys.argv[1:]
    tests = {"determinism": determinism, "invalid_sources": invalid_sources,
             "extensions": extensions, "options": options}
    with tempfile.TemporaryDirectory(prefix="content-", dir=work) as temp:
        tests[case](executable, Path(content), Path(temp))
