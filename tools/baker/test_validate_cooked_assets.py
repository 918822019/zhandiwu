#!/usr/bin/env python3
"""给校验器喂入有意改坏的副本，确认它能在正确的一关报错。"""
import json
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile


# 偏移量从文件第 0 字节开始。< 指小端序，4s 是类型标记，两个 H 是版本和格式字段，Q 是 CRC64。
CRC_OFFSET = struct.calcsize("<4sHH")
PAYLOAD_OFFSET = struct.calcsize("<4sHHQ")
FIRST_GEOMETRY = PAYLOAD_OFFSET + struct.calcsize("<HH")  # 静态几何数、建筑数


# 从第一条静态几何记录走到第一栋建筑，再跳过件数和地基掩码，定位邻接表第 0 行。
# 不硬编码示例地图的总长度，因为盒子和凸包占的字节数不同。
def first_support_row(data):
    static_count = struct.unpack_from("<H", data, PAYLOAD_OFFSET)[0]
    offset = FIRST_GEOMETRY
    for _ in range(static_count):
        tag = data[offset]
        offset += struct.calcsize("<B3f")  # 标签和中心
        if tag == 0:
            offset += struct.calcsize("<4f")  # 三个半尺寸和一个角度
        elif tag == 1:
            count = data[offset]
            offset += 1 + count * struct.calcsize("<3f")  # 顶点数及每个顶点的局部 XYZ
        else:
            raise ValueError(f"unexpected geometry tag {tag}")
    return offset + struct.calcsize("<BQ")


# CTest 传入只读成品目录和可写构建目录。with 结束时，即使有用例失败，临时副本也会自动清理。
def main():
    cooked, work = map(Path, sys.argv[1:])
    script = Path(__file__).with_name("validate_cooked_assets.py")
    # 从被测脚本借用 CRC 算法来构造样本。run_path 不会触发该脚本的命令行入口。
    crc64 = runpy.run_path(str(script))["crc64"]
    with tempfile.TemporaryDirectory(prefix="mutations-", dir=work) as tmp:
        path = Path(tmp)

        # 每个失败用例从完整资源重新复制，避免上一个用例残留的错误盖住当前应触发的检查。只修改临时目录里的副本。
        def restore():
            for asset in cooked.iterdir():
                if asset.is_file():
                    shutil.copyfile(asset, path / asset.name)
            # v2 的二进制和审阅文件都在 maps 子目录中，测试只能改副本。
            if (cooked / "maps").is_dir():
                shutil.copytree(cooked / "maps", path / "maps", dirs_exist_ok=True)

        # 不仅要校验器以失败退出，错误信息还得命中本用例预期的原因，避免因意外的缺文件或读写错误而误判通过。
        def reject(label, expected):
            result = subprocess.run([sys.executable, str(script), str(path)],
                                    capture_output=True, text=True)
            if result.returncode != 1 or expected not in result.stderr:
                raise RuntimeError(f"{label} not rejected as expected: {result.stdout} {result.stderr}")
            print(f"PASS reject {label}: {result.stderr.strip()}")

        # 在临时副本里制造错误。有些用例故意重新计算 CRC，让文件通过字节校验，再观察能否被几何或姿势检查拦下。
        def edit_payload(filename, change, new_crc=True):
            f = path / filename
            data = bytearray(f.read_bytes())
            change(data)
            if new_crc:
                struct.pack_into("<Q", data, CRC_OFFSET, crc64(data[PAYLOAD_OFFSET:]))
            f.write_bytes(data)
            return struct.unpack_from("<Q", data, CRC_OFFSET)[0]

        meta = path / "rotterdam_greybox.json"

        # 地图的 JSON 也保存负载 CRC。改动地图后要同步这个值，否则只能测到两份文件不配套。
        def edit_map(fmt, offset, value):
            crc = edit_payload("rotterdam_greybox.simmap", lambda b: struct.pack_into(fmt, b, offset, value))
            data = json.loads(meta.read_text(encoding="utf-8"))
            data["crc64"] = f"{crc:016x}"
            meta.write_text(json.dumps(data), encoding="utf-8")

        # 翻转末字节的最低位，字节总数保持不变。
        def flip_last_bit(data):
            data[-1] ^= 1

        # 故意沿用旧校验值。这个用例应该在读头之后立即失败。
        restore()
        edit_payload("bf_tactical.simanim", flip_last_bit, new_crc=False)
        reject("CRC corruption", "CRC64 mismatch")

        # 互换第一张面的两种绕序。两者仍相反，但现在模拟面的法线朝里，校验器必须检查实际几何。
        restore()
        data = json.loads(meta.read_text(encoding="utf-8"))
        face = data["static_geometry"][0]
        face["triangles_sim"][0], face["triangles_ue"][0] = face["triangles_ue"][0], face["triangles_sim"][0]
        meta.write_text(json.dumps(data), encoding="utf-8")
        reject("CRC-valid inward triangle", "output face not outward")

        # 跳过首个动作的帧数和首根胶囊的两个 XYZ 端点，紧随其后的浮点数是半径。
        restore()
        radius = PAYLOAD_OFFSET + struct.calcsize("<H6f")
        edit_payload("bf_tactical.simanim", lambda b: struct.pack_into("<f", b, radius, 0))
        reject("CRC-valid degenerate capsule", "invalid capsule radius")

        restore()
        # 示例第一条静态记录是盒子。跳过标签和中心，令 X 半尺寸为零，盒子就被压成了一个面。
        edit_map("<f", FIRST_GEOMETRY + struct.calcsize("<B3f"), 0)
        reject("CRC-valid degenerate box", "invalid box")

        restore()
        # 角度紧跟在中心与半尺寸后面。即使转两圈后顶点不变，也超出了允许的正负一圈。
        edit_map("<f", FIRST_GEOMETRY + struct.calcsize("<B6f"), 720)
        reject("CRC-valid invalid box angle", "invalid box")

        restore()
        # 清空 0 号柱的整行。另一个柱子仍能托住横梁，单查可达性会漏掉这条被删的边。
        row = first_support_row((path / "rotterdam_greybox.simmap").read_bytes())
        edit_map("<Q", row, 0)
        reject("CRC-valid non-geometric support edge", "support graph not geometric")

        # 只留旧动作包也要报错，避免把旧包误当成鹿特丹示例要求的完整七动作包。
        restore()
        (path / "bf_tactical.simanim").unlink()
        reject("missing seven-action package", "missing bf_tactical.simanim")

        # 老命令单独生成的目录只跑上面的用例。完整验收由 CTest 同时提供新旧两套成品。
        if not (cooked / "maps").is_dir():
            return 0

        v2_file = "maps/rotterdam_greybox.simmap"
        weapon_file = "weapons.simwep"

        def update_json(name, change):
            file = path / name
            doc = json.loads(file.read_text(encoding="utf-8"))
            change(doc)
            file.write_text(json.dumps(doc), encoding="utf-8")

        # 同步每个关联的 CRC，让样本可以通过校验值检查，继续走到真正想测的分支。
        def edit_v2(change):
            crc = edit_payload(v2_file, change)
            update_json("maps/rotterdam_greybox.json", lambda doc: doc.update(crc64=f"{crc:016x}"))

            def update_manifest(doc):
                entry = next(m for m in doc["maps"] if m["smap_v2_path"] == v2_file)
                entry["crc64_v2"] = f"{crc:016x}"

            update_json("maps_manifest.json", update_manifest)

        def edit_weapon(offset):
            def flip(data):
                data[PAYLOAD_OFFSET + offset] ^= 1

            crc = edit_payload(weapon_file, flip)
            update_json("weapons_catalog.json", lambda doc: doc.update(crc64=f"{crc:016x}"))

        restore()
        edit_payload(v2_file, flip_last_bit, new_crc=False)
        reject("SMAP v2 CRC corruption", "CRC64 mismatch")

        restore()
        # 鹿特丹的 v2 比 v1 多出一个尾块。跳过尾块第一字节的长度，把主题首字母改成非法字符。
        start = (path / "rotterdam_greybox.simmap").stat().st_size
        edit_v2(lambda data: struct.pack_into("<B", data, start + 1, ord("!")))
        reject("SMAP v2 illegal theme", "invalid theme_id")

        restore()
        edit_v2(lambda data: data.pop())
        reject("SMAP v2 truncated point", "truncated payload")

        restore()
        edit_v2(lambda data: data.append(0))
        reject("SMAP v2 extra byte", "unparsed trailing payload")

        restore()
        # 从几何末尾跳过带长度的主题与模式，接下来是据点数、名称和坐标。把 A 放到矮墙内。
        data = (path / v2_file).read_bytes()
        flags = start + 1 + data[start]
        flags += 1 + data[flags]
        center = flags + 2 + data[flags + 1]
        edit_v2(lambda data: struct.pack_into("<3f", data, center, -13.3, 0, -14.3))
        reject("SMAP v2 flag inside cover", "blocked flag A")

        # 每个精确出生点占 13 字节，首字节是队号，后面是三个坐标。从文件末尾倒推即可定位。
        # 旧样本有一个已知问题点。测试旧包时只替换这个点，避免旧问题掩盖本次故意制造的错误。
        review = "maps/rotterdam_greybox.json"
        original = json.loads((cooked / review).read_text(encoding="utf-8"))
        index = 8 if original["crc64"] == "2f1fc20c9181052d" else 15

        def move_spawn(i, position):
            offset = (i - len(original["local_spawns"])) * struct.calcsize("<B3f") + 1
            edit_v2(lambda data: struct.pack_into("<3f", data, offset, *position))
            update_json(review, lambda doc: doc["local_spawns"][i].update(pos_sim_m=position))

        # 靠墙、靠柱两例都距侧面 30 厘米，只有把人的半径也算进去才会发现冲突。
        for label, position, reason in (
                ("floating", [900, 0.1, 900], "unsupported"),
                ("near wall", [-13.8, 0.1, -14.3], "blocked"),
                ("near pillar", [-26.3, 0.1, -23.35], "blocked"),
                ("buried", [6, 0, 14], "blocked")):
            restore()
            move_spawn(index, position)
            reject(f"SMAP v2 spawn {label}", f"{reason} local spawn {index}")

        # 新包即使把第 8 号点移回旧坐标，重新得到旧 CRC，也必须能报出冲突。
        if "summary" in original:
            restore()
            move_spawn(8, [-8, 0.1, -12])
            reject("regressed Rotterdam spawn", "blocked local spawn 8")
            restore()
            update_json(review, lambda doc: doc["summary"].update(max_support_depth=1))
            reject("incorrect support depth", "summary max_support_depth mismatch")

        restore()
        edit_payload(weapon_file, flip_last_bit, new_crc=False)
        reject("SWEP CRC corruption", "CRC64 mismatch")

        restore()
        edit_weapon(36)  # 哈希的最低字节。
        reject("SWEP slug hash", "SWEP slug hash mismatch")

        restore()
        edit_weapon(63)  # 第一条记录的最后一个填充字节。
        reject("SWEP slug padding", "invalid SWEP slug padding")

        restore()
        # 第五条记录的举枪步数由 8 改成 9，同时更新清单，只有核对冻结基线才能发现改动。
        edit_weapon(4 * 64 + 10)
        update_json("weapons_catalog.json", lambda doc: doc["weapons"][4].update(raise_ticks=9))
        reject("SWEP frozen values", "changed frozen weapon 4")

        restore()
        # 数量在文件头，不在 CRC 覆盖范围内。仅改这里也必须被发现。
        edit_payload(weapon_file, lambda data: struct.pack_into("<H", data, 6, 1), new_crc=False)
        reject("SWEP header count", "SWEP count/size mismatch")

        # 下面只改 JSON，确保清单和二进制里的交叉引用确实被核对。
        restore()
        update_json("weapons_catalog.json", lambda doc: doc["weapons"][0].update(damage=35))
        reject("SWEP catalog value", "invalid SWEP 0 damage")

        restore()
        update_json("maps_manifest.json", lambda doc: doc["maps"][0].update(flag_count=99))
        reject("map summary", "manifest flag_count mismatch")

        restore()
        update_json("modes_catalog.json", lambda doc: doc.update(default_mode_id="missing"))
        reject("unknown mode", "unknown default_mode_id")

        restore()
        update_json("factions_catalog.json", lambda doc: doc["factions"][0].update(default_weapon_id=64))
        reject("unknown faction loadout", "unknown default_weapon_id")

        # 旧目录可以缺少任一份清单。若存在，逐一测试错误的编号、短标识、掩码和说明。
        for key, field, value, reason in (
                ("gadgets", "id", False, "invalid gadgets id"),
                ("gadgets", "slug", "ammo_crate", "invalid gadgets identity"),
                ("gadgets", "summary_zh", " ", "invalid text field summary_zh"),
                ("perks", "bit", 1, "invalid perks bit"),
                ("perks", "mask", 3, "invalid perk mask"),
                ("perks", "name_en", "Flak Armor", "invalid perks identity")):
            filename = f"{key}_catalog.json"
            if (cooked / filename).is_file():
                restore()
                update_json(filename, lambda doc: doc[key][0].update({field: value}))
                reject(f"{key} {field}", reason)
    return 0


if __name__ == "__main__":
    sys.exit(main())
