#!/usr/bin/env python3
"""独立检查 SMAP v1/v2、SANM v1、SWEP v1 及配套清单，不调用 C++ 烘焙器。"""
import argparse
import collections
import hashlib
from itertools import combinations
import json
import math
from pathlib import Path
import re
import struct
import sys


# 核验不满足此项条件时立即抛出带有具体原因的异常，便于定位是哪份资产或哪个字段出错。
def need(condition, message):
    if not condition:
        raise ValueError(message)


# Python 默认会把重复键悄悄覆盖，也能接受 NaN。校验成品时应把这两种输入都报告出来。
def load_json(path):
    def unique(pairs):
        obj = {}
        for key, value in pairs:
            need(key not in obj, f"{path}: duplicate JSON key {key}")
            obj[key] = value
        return obj

    def finite(token):
        value = float(token)
        need(math.isfinite(value), f"{path}: non-finite number")
        return value

    obj = json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique,
                     parse_float=finite, parse_constant=finite)
    need(isinstance(obj, dict), f"{path}: expected a JSON object")
    return obj


def valid_text(value):
    if not isinstance(value, str) or not value.strip() or "\0" in value:
        return False
    # 遇到不完整的 Unicode 转义，转回 UTF-8 时就会报错。
    value.encode("utf-8")
    return True


def text_fields(item, *keys):
    for key in keys:
        need(valid_text(item[key]), f"invalid text field {key}")


def identifier(value, limit=64):
    return (isinstance(value, str) and 1 <= len(value) <= limit and
            re.fullmatch(r"[a-z0-9_-]+", value) is not None)


# Python 把 True 和 1 看作相等，所以遇到整数或浮点字段要先排除布尔值。
def integer(value, low, high):
    return type(value) is int and low <= value <= high


def number(value):
    return type(value) in (int, float) and math.isfinite(value)


# JSON 用十进制显示。把它舍入到文件实际使用的单精度，再比较每一位，避免较宽的误差范围漏掉损坏。
def f32(value):
    need(number(value), "invalid float")
    return struct.pack("<f", value)


# 一个字节只有 256 种取值。先把每一种做八次移位的结果存下来，检查整份文件时每个字节只需查一次表。
CRC_MASK = (1 << 64) - 1


def crc_byte(byte):
    crc = byte << 56
    for _ in range(8):
        crc = ((crc << 1) ^ (0x42F0E1EBA9EA3693 if crc >> 63 else 0)) & CRC_MASK
    return crc


CRC_TABLE = tuple(crc_byte(byte) for byte in range(256))


def crc64(data):
    crc = 0
    for byte in data:
        crc = ((crc << 8) & CRC_MASK) ^ CRC_TABLE[(crc >> 56) ^ byte]
    return crc


# 游标记录二进制文件接下来要读的位置。独立用 Python 逐字段读取，便于交叉检查 C++ 烘焙器实际写出的布局。
class Reader:
    # 先核对 16 字节头的类型标记、版本和格式字段，再核对负载 CRC。成功后 offset 从负载起点计数，后续读字段不用再加文件头的长度。
    def __init__(self, path, magic, field, version=1):
        data = path.read_bytes()
        need(len(data) >= 16, f"{path}: short header")
        tag, actual_version, self.field, self.crc = struct.unpack_from("<4sHHQ", data)
        # SWEP 在该位置存可变的记录数，读完后再和清单及负载长度核对。
        need(tag == magic and actual_version == version and (field is None or self.field == field),
             f"{path}: invalid header")
        self.header = data[:16]
        self.data = data[16:]
        need(crc64(self.data) == self.crc, f"{path}: CRC64 mismatch")
        self.offset = 0

    # 把格式字符串统一加上小端标记，确认本字段仍在文件内再解码。游标只在完整字段读取成功时前移。
    def read(self, fmt):
        fmt = "<" + fmt
        end = self.offset + struct.calcsize(fmt)
        need(end <= len(self.data), "truncated payload")
        values = struct.unpack_from(fmt, self.data, self.offset)
        self.offset = end
        return values[0] if len(values) == 1 else values

    # 长度前缀数的是字节，先按字节切出字符串，再还原文字。
    def string(self, label, limit, encoding="ascii"):
        size = self.read("B")
        need(1 <= size <= limit, f"invalid {label} length")
        return self.read(f"{size}s").decode(encoding)

    # 所有声明的记录读完后还必须刚好到负载末尾，尾随多余字节也算格式不一致。
    def done(self):
        need(self.offset == len(self.data), "unparsed trailing payload")


# 元数据来自 JSON，也可能含字符串、缺少分量或含无效数。统一要求三维有限坐标，供后续几何比较使用。
def vec(v, limit=100000):
    need(isinstance(v, (list, tuple)) and len(v) == 3 and
         all(number(x) and abs(x) <= limit for x in v), f"invalid vector {v}")
    return tuple(v)


# 对应分量相减得到两点间的位移，可据此构造面的边向量。
def sub(a, b):
    return tuple(x - y for x, y in zip(a, b))


# 各分量分别相加，把相对中心的顶点放回世界位置时用它叠加偏移。
def add(a, b):
    return tuple(x + y for x, y in zip(a, b))


# 对应分量乘积求和，可度量沿法线的有符号投影，用来判断点在面的哪侧。
def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


# 两条边的叉积垂直于它们组成的面，交换边的次序会反转方向。
def cross(a, b):
    return (a[1]*b[2] - a[2]*b[1], a[2]*b[0] - a[0]*b[2], a[0]*b[1] - a[1]*b[0])


# 逐坐标检查绝对与相对容差，容许 JSON 坐标与二进制浮点数之间微小的舍入差。
def near(a, b):
    return all(math.isclose(x, y, abs_tol=1e-4, rel_tol=1e-7) for x, y in zip(a, b))


# 返回所有点在三个轴上的范围，并拒绝厚度几乎为零的几何，防止展平成一张纸的形状进入碰撞场。
def bounds(points):
    lo = tuple(min(p[i] for p in points) for i in range(3))
    hi = tuple(max(p[i] for p in points) for i in range(3))
    need(all(h-l >= 0.001999 for l, h in zip(lo, hi)), "degenerate geometry")
    return lo, hi


# 只算一次包围盒、平面和三角形。后面核验支撑关系、出生点和地图摘要时都可以直接复用。
Geometry = collections.namedtuple("Geometry", "name tag rotated box planes triangles")


# 将盒子的中心、半尺寸及绕 Z 的角度展开为八个角，或把凸包局部点平移到中心。
def read_geometry(r, audit):
    tag, center = r.read("B"), vec(r.read("3f"))
    need(isinstance(audit, dict), "invalid geometry metadata")
    angle = 0.0
    if tag == 0:
        half, angle = vec(r.read("3f")), r.read("f")
        need(min(half) >= 0.001 and math.isfinite(angle) and abs(angle) <= 360, "invalid box")
        # 旧版没有角度字段，默认不旋转。仅比较顶点会漏掉转一整圈或对称盒子转半圈的情况。
        if angle or "rotation_z_degrees" in audit:
            need(f32(audit.get("rotation_z_degrees", 0)) == f32(angle), "box rotation mismatch")
        c, s = math.cos(math.radians(angle)), math.sin(math.radians(angle))
        points = []
        for i in range(8):
            x, y, z = (half[j] * (1 if i & (1 << j) else -1) for j in range(3))
            points.append(add(center, (c*x-s*y, s*x+c*y, z)))
    elif tag == 1:
        need("rotation_z_degrees" not in audit, "unexpected hull rotation")
        count = r.read("B")
        need(4 <= count <= 32, "invalid hull count")
        points = [add(center, vec(r.read("3f"))) for _ in range(count)]
    else:
        raise ValueError(f"unknown geometry tag {tag}")
    for p in points:
        vec(p)
    box = bounds(points)
    need(len(set(points)) == len(points), "duplicate hull vertices")
    planes, triangles = check_winding(points, audit)
    return Geometry(audit["name"], tag, angle != 0, box, planes, triangles)


# 文件内几何用于核对顶点集合，JSON 额外提供面的索引。逐面检查交换顶点后的绕序、朝向和凸性，再数有向边验证外壳闭合。
def check_winding(points, meta):
    vertices = [vec(p) for p in meta["vertices_sim_m"]]
    need(len(vertices) == len(points), "metadata vertex count mismatch")
    # 匹配一个就取走一个。同一个二进制顶点不能反复用来证明多个 JSON 顶点存在。
    unmatched = list(points)
    ordered = []
    for p in vertices:
        match = next((i for i, q in enumerate(unmatched) if near(p, q)), None)
        need(match is not None, "winding audit vertex not in binary geometry")
        ordered.append(unmatched.pop(match))
    source, output = meta["triangles_ue"], meta["triangles_sim"]
    need(len(source) == len(output) and len(output) >= 4, "invalid triangle counts")
    centroid = tuple(sum(p[i] for p in vertices) / len(vertices) for i in range(3))
    edges = collections.Counter()
    used = set()
    planes = []
    for old, tri in zip(source, output):
        need(len(tri) == 3 and all(type(i) is int and 0 <= i < len(vertices) for i in tri)
             and len(set(tri)) == 3, "bad triangle indices")
        need(old == [tri[0], tri[2], tri[1]], "triangle winding was not flipped")
        a, b, c = (vertices[i] for i in tri)
        n = cross(sub(b, a), sub(c, a))
        length = math.sqrt(dot(n, n))
        need(length > 1e-9, "degenerate triangle")
        n = tuple(x / length for x in n)
        need(dot(n, sub(centroid, a)) < -1e-6, "output face not outward")
        need(all(dot(n, sub(p, a)) <= 1.1e-4 for p in vertices), "nonconvex triangle")
        planes.append((a, n))
        for i in range(3):
            edges[(tri[i], tri[(i+1) % 3])] += 1
        used.update(tri)
    need(len(used) == len(vertices) and all(count == 1 and edges[(v, u)] == 1
         for (u, v), count in list(edges.items())), "open/nonmanifold hull")
    # JSON 描述面的连接顺序。算角色与面的距离时用这个顺序还原二进制中的顶点，避免文本舍入影响结果。
    return planes, [tuple(ordered[i] for i in tri) for tri in output]


# 在标记的水平位置竖一条直线。凸体内部的点都在每个面的内侧，朝上的面限制最高点，朝下的面限制最低点。
# 这样求得的是脚下斜坡的实际高度。直接取整个包围盒的顶面会误以为坡脚和坡顶一样高。
def vertical_span(planes, x, z):
    lo, hi = -math.inf, math.inf
    for (ax, ay, az), (nx, ny, nz) in planes:
        side = nx * (x - ax) + nz * (z - az)
        if abs(ny) <= 1e-7:
            # 竖直侧面只限制水平位置。如果整条线都在外侧，就不可能碰到这块几何体。
            if side > 1e-5:
                return None
            continue
        y = ay - side / ny
        if ny > 0:
            hi = min(hi, y)
        else:
            lo = max(lo, y)
        if lo > hi + 1e-5:
            return None
    return lo, hi


# 允许边界相切。只让出十万分之一米抵消单精度舍入，不给角色额外缩小碰撞半径。
EPS = 1e-5
BODY_RADIUS = 0.35
BODY_HEIGHT = 1.80
BODY_RADIUS_SQ = (BODY_RADIUS - EPS)**2


# 用水平面裁剪多边形。一条边的两端分居平面上下时，按高度比例在边上补一个交点。
def clip_height(polygon, height, keep_above):
    result = []
    for i, b in enumerate(polygon):
        a = polygon[i - 1]
        if (a[1] < height < b[1]) or (b[1] < height < a[1]):
            t = (height - a[1]) / (b[1] - a[1])
            result.append((a[0] + t*(b[0] - a[0]), height, a[2] + t*(b[2] - a[2])))
        inside = b[1] >= height if keep_above else b[1] <= height
        if inside:
            result.append(b)
    return result


def touches_side(shape, x, z, feet, head):
    # 斜坡和倾斜盒子的包围盒里可能有空隙。先只留下脚底到头顶之间的面，再沿边找最近点。
    # 圆心在物体投影内的情况已由竖线检查覆盖。其余情况只要有一条边进入圆内，就会卡住角色。
    for triangle in shape.triangles:
        polygon = clip_height(triangle, feet, keep_above=True)
        polygon = clip_height(polygon, head, keep_above=False)
        for i, b in enumerate(polygon):
            a = polygon[i - 1]
            ux, uz = b[0] - a[0], b[2] - a[2]
            dx, dz = x - a[0], z - a[2]
            # t=0、1 分别是边的两个端点。竖边投影成一个点，取任一端即可。
            length_sq = ux*ux + uz*uz
            t = min(1, max(0, (dx*ux + dz*uz) / length_sq)) if length_sq else 0
            if (dx - t*ux)**2 + (dz - t*uz)**2 < BODY_RADIUS_SQ:
                return True
    return False


def check_standing_space(position, label, statics, pieces, *, spawn=False, legacy_spawn=False):
    x, y, z = position
    # 旧港区据点比桥面低 1 厘米，保留 2 厘米的标记容差。角色出生时则不能埋进地面。
    feet = y + EPS + (0 if spawn else 0.02)
    head = y + BODY_HEIGHT - EPS
    ground = y - 0.11 - EPS
    pad = BODY_RADIUS if spawn else EPS
    supported = False
    # 建筑倒塌后据点和出生点仍要可用，所以只有固定几何可以当地板，两类几何都可能挡住角色。
    for fixed, shapes in ((True, statics), (False, pieces)):
        for shape in shapes:
            lo, hi = shape.box
            if hi[1] < ground or lo[1] >= head:
                continue
            if not (lo[0] - pad <= x <= hi[0] + pad and lo[2] - pad <= z <= hi[2] + pad):
                continue
            # 算圆心到外框最近点的水平距离。正放盒子的外框就是它本身，无需再遍历三角形。
            dx = max(0, lo[0] - x, x - hi[0])
            dz = max(0, lo[2] - z, z - hi[2])
            plain_box = shape.tag == 0 and not shape.rotated
            if dx <= EPS and dz <= EPS:
                span = (lo[1], hi[1]) if plain_box else vertical_span(shape.planes, x, z)
                if span is not None:
                    bottom, top = span
                    if fixed and ground <= top <= feet:
                        supported = True
                    need(top <= feet or bottom >= head, f"blocked {label} by {shape.name}")
            if not spawn or hi[1] <= feet or dx*dx + dz*dz >= BODY_RADIUS_SQ:
                continue
            if plain_box or touches_side(shape, x, z, feet, head):
                if legacy_spawn and fixed and shape.name == "cover_A_2":
                    print("LEGACY: frozen Rotterdam v2 local spawn 8 overlaps cover_A_2")
                    continue
                raise ValueError(f"blocked {label} by {shape.name}")
    need(supported, f"unsupported {label}")


# 从全部现存地基开始逐层搜索。每轮只看上轮第一次找到的构件，地基是第 1 层。
# 同一块楼板同时被多根柱子托住时只计一次，第一次到达它的层数就是最短承重路径的长度。
def support_layers(alive, foundation, supports):
    layer = alive & foundation
    visited = depth = 0
    while layer:
        depth += 1
        visited |= layer
        above = 0
        while layer:
            i = layer.bit_length() - 1  # 最高的那一位给出一件构件的编号
            above |= supports[i]
            layer ^= 1 << i
        layer = above & alive & ~visited
    return visited, depth


def reachable(alive, foundation, supports):
    return support_layers(alive, foundation, supports)[0]


# 根据导出的部件包围盒重新计算谁托住谁，随后与文件记录的支撑关系核对。
def expected_graph(pieces, ground):
    boxes = [p.box for p in pieces]
    # 第 i 行的第 j 位若为 1，表示 i 托着 j。固定留足 64 行，未使用的行也要与文件里的零逐个核对。
    foundation, supports = 0, [0] * 64
    for i, (lo, hi) in enumerate(boxes):
        need(lo[1] >= ground - 0.08002, "piece below foundation")
        if abs(lo[1] - ground) <= 0.08001:
            foundation |= 1 << i
        for j, (bl, bh) in enumerate(boxes):
            if i == j:
                continue
            ox = min(hi[0], bh[0]) - max(lo[0], bl[0])
            oz = min(hi[2], bh[2]) - max(lo[2], bl[2])
            if (bl[1]+bh[1] > lo[1]+hi[1] and abs(bl[1]-hi[1]) <= 0.08001
                    and ox > 1e-5 and oz > 1e-5):
                supports[i] |= 1 << j
    return foundation, supports


# 从二进制解出的记录是对照值。JSON 可多存 UE 厘米坐标，但不能少字段、换队伍或调换记录顺序。
def check_markers(document, key, records):
    items = document[key]
    need(isinstance(items, list) and len(items) == len(records), f"{key} count mismatch")
    for i, (item, record) in enumerate(zip(items, records)):
        for field, expected in record.items():
            actual = item[field]
            if isinstance(expected, tuple):
                matches = all(f32(a) == f32(b) for a, b in zip(vec(actual), expected))
            elif isinstance(expected, float):
                matches = f32(actual) == f32(expected)
            else:
                matches = type(actual) is type(expected) and actual == expected
            need(matches, f"{key}[{i}].{field} mismatch")


# 只有 v2 在几何之后还有内容。每组都先读自己的数量，避免从 JSON 猜测下一组的起点。
def check_map_tail(r, meta, entry, statics, pieces, legacy_rotterdam):
    theme = r.string("theme_id", 64)
    mode = r.string("default_mode", 64)
    need(identifier(theme), "invalid theme_id")
    need(identifier(mode), "invalid default_mode")

    flags = []
    count = r.read("B")
    need(1 <= count <= 8, "expected 1..8 flags")
    for _ in range(count):
        name = r.string("flag name", 16, "utf-8")
        # 据点名可以含汉字，但不能混入换行等控制字符，也不能与其他据点重名。
        need(valid_text(name) and all(ord(c) >= 32 and ord(c) != 127 for c in name)
             and all(f["name"] != name for f in flags), "invalid or duplicate flag name")
        center, radius = vec(r.read("3f")), r.read("f")
        need(math.isfinite(radius) and radius > 0, "invalid flag radius")
        check_standing_space(center, f"flag {name}", statics, pieces)
        flags.append(dict(name=name, center_sim_m=center, radius_m=radius))

    zones = []
    count = r.read("B")
    need(count <= 16, "too many spawn zones")
    for _ in range(count):
        team, center, half = r.read("B"), vec(r.read("3f")), vec(r.read("3f"))
        need(team <= 1 and min(half) > 0, "invalid spawn zone")
        zones.append(dict(team=team, center_sim_m=center, half_extent_sim_m=half))

    points = []
    count = r.read("B")
    need(count <= 64, "too many local spawns")
    for _ in range(count):
        team = r.read("B")
        need(team <= 1, "invalid local spawn team")
        points.append(dict(team=team, pos_sim_m=vec(r.read("3f"))))
    # 先确认末尾没有截断或多余字节，再查站位。损坏的旧样本也能优先报告格式问题。
    r.done()
    for i, point in enumerate(points):
        check_standing_space(point["pos_sim_m"], f"local spawn {i}", statics, pieces, spawn=True,
                             legacy_spawn=legacy_rotterdam and i == 8)

    # 出生区和据点还会显示在选图清单里。精确出生点只写在地图及同名 JSON 中。
    for document in (meta, entry):
        if document is not None:
            need(document["theme_id"] == theme and document["default_mode"] == mode,
                 "map theme_id/default_mode mismatch")
            check_markers(document, "flags", flags)
            check_markers(document, "spawns", zones)
    check_markers(meta, "local_spawns", points)


# 靶场的楼必须真的能局部倒塌。试着每次去掉一根柱子，再检查是否有二层构件失去支撑。
def check_bunker(pieces, foundation, supports):
    need(12 <= len(pieces) <= 20, "invalid bunker piece count")
    alive = (1 << len(pieces)) - 1
    upper = sum(1 << i for i, p in enumerate(pieces) if p.box[0][1] >= 1.8)
    for i in range(len(pieces)):
        if foundation & (1 << i):
            remaining = alive & ~(1 << i)
            if upper & remaining & ~reachable(remaining, foundation, supports):
                return
    raise ValueError("no upper storey collapses after removing a key pillar")


# 靶场由轴对齐的长方体搭成。沿三个轴都重叠才是穿模，共用一个面则只是接触。
def check_range(meta, static, pieces):
    def overlaps(a, b):
        return all(min(a[1][i], b[1][i]) - max(a[0][i], b[0][i]) > 1e-5 for i in range(3))

    boxes = [p.box for p in static]
    structures = [p.box for p in pieces]
    names = [p.name for p in static]
    need(names.count("range_floor") == 1 and len(meta["buildings"]) == 2, "missing range floor/bunkers")
    floor = boxes[names.index("range_floor")]
    walls = [item.tag for item, (lo, hi) in zip(static, boxes)
             if abs(lo[1] - floor[1][1]) < 1e-5 and 0.84999 <= hi[1] - lo[1] <= 1.00001]
    need(len(walls) >= 12 and set(walls) == {0, 1}, "expected 12 or more box/hullbox low walls")
    need(not any(overlaps(a, b) for a, b in combinations(boxes + structures, 2)), "overlapping range geometry")

    flags = meta["flags"]
    need(len(flags) == 3 and all(f["radius_m"] == 6 for f in flags), "invalid range flags")
    centers = [(f["center_sim_m"][0], f["center_sim_m"][2]) for f in flags]
    need(all(math.dist(a, b) >= 14 for a, b in combinations(centers, 2)), "range flags too close")

    # 出生区允许伸进地板，但要避开周围的墙和建筑。人物站立时，脚底以上还要留出 1.8 米。
    zones = {}
    obstacles = [b for b in boxes if b != floor] + structures
    for item in meta["spawns"]:
        p, half = item["center_sim_m"], item["half_extent_sim_m"]
        zone = sub(p, half), add(p, half)
        need(not any(overlaps(zone, b) for b in obstacles), "spawn zone overlaps range geometry")
        zones[item["team"]] = zone
    need(set(zones) == {0, 1} and len(meta["spawns"]) == 2, "expected two range zones")
    for lo, hi in zip(zones[0], reversed(zones[1])):
        need(near((lo[0], lo[2]), (-hi[0], -hi[2])), "asymmetric range zones")
    positions = []
    for item in meta["local_spawns"]:
        p = item["pos_sim_m"]
        zone = zones[item["team"]]
        need(f32(p[1]) == f32(0.1) and 0 <= p[1] - floor[1][1] <= 0.11, "invalid spawn height")
        need(all(zone[0][i] <= p[i] <= zone[1][i] for i in range(3)), "spawn outside home zone")
        body = sub(p, (BODY_RADIUS, 0, BODY_RADIUS)), add(p, (BODY_RADIUS, BODY_HEIGHT, BODY_RADIUS))
        need(all(floor[0][i] <= body[0][i] and body[1][i] <= floor[1][i] for i in (0, 2)),
             "spawn outside range floor")
        need(not any(overlaps(body, b) for b in obstacles), "blocked local spawn")
        positions.append(p)
    need(all(math.dist(a, b) >= 2 * BODY_RADIUS for a, b in combinations(positions, 2)), "overlapping local spawns")


# 旧审阅文件没有 summary。一旦提供了摘要，就要用实测的全部碰撞体和承重图核对每一项。
def check_summary(summary, shapes, depth):
    need(isinstance(summary, dict), "invalid map summary")
    for key, index, extreme in (("bounds_min_m", 0, min), ("bounds_max_m", 1, max)):
        expected = tuple(extreme(shape.box[index][i] for shape in shapes) for i in range(3))
        need(near(vec(summary[key]), expected), f"summary {key} mismatch")
    for key, expected in (("max_support_depth", depth),
                          ("rotated_box_count", sum(shape.rotated for shape in shapes)),
                          ("hull_count", sum(shape.tag == 1 for shape in shapes))):
        need(type(summary[key]) is int and summary[key] == expected, f"summary {key} mismatch")


# 旧样本第 8 号出生点距矮墙仅 10 厘米。只有整份旧 SMAP 逐字节一致时才允许这处历史重叠。
# 新烘焙的图已把该点移开，哪怕有人只改一个坐标再重算 CRC，也不能走旧样本兼容逻辑。
OLD_ROTTERDAM_SHA256 = "37668dc38d9c1ad1eb0301f4ad1544079e9b69a1ce0e90ddff91bf0d77774e3e"


# 地图校验需要同名 JSON。先核对版本、坐标约定与 CRC，再把静态几何、每栋建筑和支撑图与二进制逐项比较。
def validate_map(path, version=1, entry=None):
    r = Reader(path, b"SMAP", 0, version)
    meta = load_json(path.with_suffix(".json"))
    need(meta["format"] == f"SMAP v{version}" and meta["coordinates"] == "RH-YUp-m" and
         meta["source_coordinates"] == "LH-ZUp-cm" and meta["crc64"] == f"{r.crc:016x}", "metadata mismatch")
    nstatic, nbuild = r.read("HH")
    need(nstatic <= 128 and nbuild <= 16, "map count exceeds limits")
    for key, count in (("static_geometry", nstatic), ("buildings", nbuild)):
        need(isinstance(meta[key], list) and len(meta[key]) == count, "metadata map counts differ")
    static = [read_geometry(r, audit) for audit in meta["static_geometry"]]
    # 示例场景另有布局要求。以后新增的地图仍会走通用的几何与支撑检查。
    greybox = path.stem == "rotterdam_greybox"
    proving_ground = version == 2 and path.stem == "proving_ground"
    if greybox:
        need(nbuild == 4 and nstatic >= 17, "greybox missing buildings/static geometry")
        heights = [p.box[1][1] - p.box[0][1] for p in static]
        need(sum(0.84999 <= h <= 1.00001 for h in heights) >= 12, "missing vaultable greybox walls")
    all_pieces = []
    max_depth = 0
    for building in meta["buildings"]:
        n, foundation = r.read("B"), r.read("Q")
        need(1 <= n <= 64, "invalid piece count")
        alive = (1 << n) - 1
        # Q 是小端无符号 64 位整数，一栋楼的整张邻接表占 64 × 8 = 512 字节，和实际件数无关。
        supports = list(r.read("64Q"))
        need(foundation and foundation & ~alive == 0 and
             all(s & ~alive == 0 for s in supports) and not any(supports[n:]), "invalid masks")
        need(len(building["pieces"]) == n and int(building["alive_mask"], 16) == alive and
             int(building["foundation_mask"], 16) == foundation, "metadata building mismatch")
        pieces = [read_geometry(r, audit) for audit in building["pieces"]]
        ground = building["ground_y_m"]
        need(number(ground), "invalid ground")
        # 按实际几何重新算支撑关系，再与文件中写入的图比较。即使文件长度和校验值都正确，连错了支撑边也应报错。
        need((foundation, supports) == expected_graph(pieces, ground), "support graph not geometric")
        supported, depth = support_layers(alive, foundation, supports)
        need(supported == alive, "unsupported initial piece")
        max_depth = max(max_depth, depth)
        need(reachable(alive & ~foundation, foundation, supports) == 0, "all columns removed")
        if greybox:
            need(12 <= n <= 24 and foundation & 3 == 3, "incorrect greybox building")
            # 关掉最低两位模拟移除两根支柱，再看哪些仍存活的构件已无法沿支撑关系连到地基。
            remaining = alive & ~3
            collapsed = remaining & ~reachable(remaining, foundation, supports)
            need(collapsed == 0x3FC, "first wing must collapse; other wing remains")
            need(all(pieces[i].box[0][1] >= 2.49 for i in range(5, 10)), "missing second-storey wall row")
        if proving_ground:
            check_bunker(pieces, foundation, supports)
        all_pieces.extend(pieces)
        print(f"  {building['name']}: {n} pieces, foundation=0x{foundation:016x}, initial BFS=0x{alive:016x}; collapse PASS")
    geometry_end = r.offset
    if version == 2:
        legacy_rotterdam = (path.name == "rotterdam_greybox.simmap" and "summary" not in meta and
                            hashlib.sha256(r.header + r.data).hexdigest() == OLD_ROTTERDAM_SHA256)
        check_map_tail(r, meta, entry, static, all_pieces, legacy_rotterdam)
        if "summary" in meta:
            check_summary(meta["summary"], static + all_pieces, max_depth)
        if greybox or proving_ground:
            need(len(meta["local_spawns"]) == 16 and
                 all(p["team"] == i % 2 for i, p in enumerate(meta["local_spawns"])),
                 "expected 16 alternating local spawns")
        if proving_ground:
            check_range(meta, static, all_pieces)
    else:
        r.done()  # v1 没有尾块，几何读完就应到文件末尾。
    # 同一个点在核心坐标和 UE 坐标下有两种写法。把模拟米制坐标换轴并乘 100，再与元数据里的厘米值核对。
    for item in meta["flags"] + meta["spawns"]:
        p = vec(item["center_sim_m"])
        ue = vec(item["center_ue_cm"], 100000 * 100)  # 同一个距离用厘米表示，数值是米的 100 倍。
        need(near((p[2]*100, p[0]*100, p[1]*100), ue), "flag/spawn coordinate mismatch")
    for flag in meta["flags"]:
        need(number(flag["radius_m"]) and flag["radius_m"] > 0, "invalid flag radius")
    for spawn in meta["spawns"]:
        need(integer(spawn["team"], 0, 1) and min(vec(spawn["half_extent_sim_m"])) > 0, "invalid spawn zone")
    if greybox or proving_ground:
        need(sorted(f["name"] for f in meta["flags"]) == ["A", "B", "C"] and
             sorted(s["team"] for s in meta["spawns"]) == [0, 1], "missing flags/spawn zones")
    print(f"PASS {path.name} (SMAP v{version}): CRC={r.crc:016x}, {nstatic} static + {len(all_pieces)} building pieces; every face outward")
    return meta, r.data[:geometry_end]


# 按文件约定读取每个动作的帧及胶囊，分别核对格式、范围和内容校验值。
def validate_anim(path):
    r = Reader(path, b"SANM", 60)
    legacy = path.stem.endswith("_legacy")
    # 文件名带 _legacy 的副本应跳过 Slide、Vault，直接在前四个动作后读取 Air。解析顺序也决定每种姿态允许的高度。
    order = [0, 1, 2, 3, 6] if legacy else list(range(7))
    counts, poses = [], []
    for a in order:
        n = r.read("H")
        counts.append(n)
        need(1 <= n <= 60, "bad action frame count")
        height = 1.35 if a in (2, 3, 4) else 1.95
        action_poses = []
        # 顺序与写入端一致。一帧 10 根胶囊，每根按两个端点和半径读 7 个浮点数，共 280 字节。
        for _ in range(n):
            pose = []
            for _ in range(10):
                values = r.read("7f")
                p, q, radius = vec(values[:3]), vec(values[3:6]), values[6]
                need(math.isfinite(radius) and 0 < radius <= 0.65, "invalid capsule radius")
                need(dot(sub(p, q), sub(p, q)) >= 1e-6, "degenerate bone segment")
                for x, y, z in (p, q):
                    need(radius <= y <= height-radius and x*x+z*z <= (0.65-radius)**2, "capsule exceeds core cylinder")
                pose.append(values)
            action_poses.append(pose)
        poses.append(action_poses)
    r.done()
    if path.stem in ("bf_tactical", "bf_tactical_legacy"):
        need(counts == ([1, 24, 1, 36, 1] if legacy else [1, 24, 1, 36, 24, 18, 1]), "tactical frame counts")
        need(poses[1][0] != poses[1][12] and poses[3][0] != poses[3][18], "locomotion must vary over time")
        if not legacy:
            need(poses[4][0][0][2] != poses[5][0][0][2] or poses[4][0][0][1] != poses[5][0][0][1],
                 "slide and vault must differ")
    print(f"PASS {path.name}: CRC={r.crc:016x}, 60 Hz, {len(order)} actions, frames={counts}, 10 capsules/frame")
    return poses


# 保存前五条记录的基线。即使二进制与清单一起写错，也能发现旧游戏数据发生变化。
FROZEN_WEAPONS = (
    # 编号对应数组下标。每行依次是短标识、开关、下面列出的七个整数和五个浮点数。
    ("assault_rifle", 4, (30, 34, 12, 90, 120, 8, 600), (650, 0.08, 2, 0.75, 0)),
    ("bolt_sniper", 0, (5, 80, 144, 240, 150, 8, 50), (880, 0.08, 2, 0.75, 0)),
    ("submachine_gun", 4, (32, 25, 9, 55, 105, 8, 800), (420, 0.08, 2, 0.75, 0)),
    ("rocket_launcher", 3, (4, 60, 90, 160, 180, 8, 80), (85, 0.02, 2, 0.75, 3)),
    ("lmg_support", 4, (60, 30, 11, 105, 195, 8, 650), (720, 0.07, 2, 0.75, 0)),
)

# 按二进制中的排列顺序列出字段及上下限，检查数值范围时同时对照 JSON。
INT_FIELDS = (("ammo", 1, 250), ("damage", 1, 255), ("fire_interval_half_ticks", 2, 600),
              ("recoil_q16", 0, 2048), ("reload_ticks", 1, 600), ("raise_ticks", 0, 60),
              ("rpm_display", 0, 65535))
FLOAT_FIELDS = (("muzzle_speed_mps", 1, 2000), ("drag", 0, 2), ("headshot_multiplier", 1, 5),
                ("limb_multiplier", 0.1, 2), ("splash_radius_m", 0, 25))


# 所有清单都先检查版本，再确认主列表非空，避免空清单因循环一次都没执行而误通过。
def catalog(directory, filename, version, key):
    doc = load_json(directory / filename)
    need(doc["format"] == version and isinstance(doc[key], list) and doc[key], f"invalid {filename}")
    return doc


def validate_weapons(directory):
    doc = catalog(directory, "weapons_catalog.json", "SWEP_CATALOG v1", "weapons")
    need(doc["binary_file"] == "weapons.simwep", "invalid SWEP path")
    r = Reader(directory / "weapons.simwep", b"SWEP", None)
    need(1 <= r.field <= 64 and r.field == len(doc["weapons"]) and len(r.data) == r.field * 64,
         "SWEP count/size mismatch")
    need(r.field >= len(FROZEN_WEAPONS), "missing legacy weapons")
    need(doc["crc64"] == f"{r.crc:016x}", "SWEP catalog CRC64 mismatch")
    slugs = set()
    for i, row in enumerate(doc["weapons"]):
        text_fields(row, "category", "name_zh", "name_en", "short_zh", "short_en", "summary_zh",
                    "summary_en", "visual_archetype", "audio_profile")
        # 0..15 共 16 字节，前两字节是编号和开关，最后两字节保留为零。
        key, flags = r.read("2B")
        need(type(row["id"]) is int and key == i == row["id"], "invalid weapon id")
        need(flags & ~7 == 0, "unknown SWEP flags")
        for bit, name in enumerate(("explosive", "can_breach", "automatic")):
            need(row[name] is bool(flags & (1 << bit)), f"SWEP {i} {name} mismatch")
        ints = r.read("2B5H")
        for value, (name, lo, hi) in zip(ints, INT_FIELDS):
            need(integer(row[name], lo, hi) and row[name] == value, f"invalid SWEP {i} {name}")
        need(r.read("H") == 0, "non-zero SWEP reserved field")

        # 16..35 为 5 个浮点数。比较前同时检查 JSON 的范围和文件中的浮点表示。
        floats = r.read("5f")
        for value, (name, lo, hi) in zip(floats, FLOAT_FIELDS):
            need(number(row[name]) and lo <= row[name] <= hi and f32(row[name]) == f32(value),
                 f"invalid SWEP {i} {name}")
        need(flags & 1 or floats[-1] == 0, "unexpected splash radius")

        # 36..39 存哈希。40..63 必须有结束符；结束符后的填充不参与哈希，但也要逐字节检查。
        hash32, padded = r.read("I24s")
        raw, terminator, padding = padded.partition(b"\0")
        need(terminator and not any(padding), "invalid SWEP slug padding")
        slug = raw.decode("ascii")
        need(identifier(slug, 23) and slug == row["slug"] and slug not in slugs, "invalid SWEP slug")
        slugs.add(slug)
        fnv = 2166136261
        for byte in raw:
            fnv = ((fnv ^ byte) * 16777619) & 0xFFFFFFFF
        need(fnv == hash32, "SWEP slug hash mismatch")

        if i < len(FROZEN_WEAPONS):
            name, bits, numbers, values = FROZEN_WEAPONS[i]
            need((slug, flags, ints) == (name, bits, numbers) and
                 all(f32(a) == f32(b) for a, b in zip(floats, values)), f"changed frozen weapon {i}")
    r.done()
    print(f"PASS weapons.simwep: CRC={r.crc:016x}, {r.field} records match weapons_catalog.json")
    return r.field


# 旧目录可以没有这两份清单。只要提供了其中一份，该清单的每个编号就必须与各端的内置约定一致。
GADGETS = (
    ("medkit", "医疗包", "Medkit"),
    ("ammo_crate", "弹药箱", "Ammo Crate"),
    ("frag_grenade", "破片手雷", "Frag Grenade"),
    ("smoke_grenade", "烟雾弹", "Smoke Grenade"),
)
PERKS = (
    ("fast_reload", "快速换弹", "Fast Reload"),
    ("flak_armor", "防爆护甲", "Flak Armor"),
    ("quick_regen", "快速恢复", "Quick Regen"),
    ("sprint_boost", "疾行突击", "Sprint Boost"),
)


def validate_loadouts(directory):
    for key, field, expected in (("gadgets", "id", GADGETS), ("perks", "bit", PERKS)):
        filename = f"{key}_catalog.json"
        if not (directory / filename).exists():
            continue
        rows = catalog(directory, filename, f"{key.upper()}_CATALOG v1", key)[key]
        need(len(rows) == len(expected), f"invalid {key} count")
        for i, (row, identity) in enumerate(zip(rows, expected)):
            need(integer(row[field], 0, len(rows) - 1) and row[field] == i, f"invalid {key} {field}")
            if key == "perks":
                # 技能可组合。第 2 位只有一个比特置 1，掩码是 1 左移 2 位，即十进制的 4。
                need(type(row["mask"]) is int and row["mask"] == 1 << i, "invalid perk mask")
            need((row["slug"], row["name_zh"], row["name_en"]) == identity, f"invalid {key} identity {i}")
            text_fields(row, "summary_zh", "summary_en")
        print(f"PASS {filename}: {len(rows)} entries")


def validate_modes(directory):
    doc = catalog(directory, "modes_catalog.json", "MODES_CATALOG v1", "modes")
    modes = set()
    for item in doc["modes"]:
        key = item["id"]
        need(identifier(key) and key not in modes, "invalid or duplicate mode id")
        modes.add(key)
        text_fields(item, "name_zh", "name_en")
        for field in ("starting_tickets", "bleed_interval_ticks", "respawn_ticks", "redeploy_ticks"):
            need(integer(item[field], 1, 65535), f"invalid mode {field}")
        radius = item["capture_radius_m"]
        need(number(radius) and 0 < radius <= 100000, "invalid capture_radius_m")
        need(integer(item["squad_size"], 1, 64) and type(item["friendly_fire"]) is bool,
             "invalid squad_size/friendly_fire")
    need(doc["default_mode_id"] in modes, "unknown default_mode_id")
    return modes


def validate_factions(directory, weapon_count):
    doc = catalog(directory, "factions_catalog.json", "FACTIONS_CATALOG v1", "factions")
    teams, slugs = set(), set()
    for item in doc["factions"]:
        team, slug = item["team_id"], item["slug"]
        need(integer(team, 0, 1) and team not in teams, "invalid or duplicate team_id")
        need(identifier(slug) and slug not in slugs, "invalid or duplicate faction slug")
        teams.add(team)
        slugs.add(slug)
        text_fields(item, "name_zh", "name_en")
        for key in ("uniform_rgb", "accent_rgb", "signal_rgb"):
            rgb = item[key]
            need(isinstance(rgb, list) and len(rgb) == 3 and all(integer(c, 0, 255) for c in rgb),
                 f"invalid {key}")
        zh, en = item["squad_callsigns_zh"], item["squad_callsigns_en"]
        need(isinstance(zh, list) and isinstance(en, list) and len(zh) == len(en) > 0 and
             all(valid_text(s) for s in zh + en), "invalid squad callsigns")
        need(integer(item["default_weapon_id"], 0, weapon_count - 1), "unknown default_weapon_id")
    need(teams == {0, 1}, "expected both factions")


# 路径由合法的地图编号拼接出来再与清单对照，不能让错误清单把校验器带到目录以外。
def validate_manifest(directory, modes, legacy):
    doc = catalog(directory, "maps_manifest.json", "MAPS_MANIFEST v1", "maps")
    need(len(doc["maps"]) >= 2, "expected at least two maps")
    ids = set()
    for entry in doc["maps"]:
        key = entry["map_id"]
        need(identifier(key) and key not in ids, "invalid or duplicate map_id")
        ids.add(key)
        text_fields(entry, "name_zh", "name_en", "description_zh", "description_en")
        need(entry["default_mode"] in modes, "unknown map default_mode")
        need(entry["smap_v2_path"] == f"maps/{key}.simmap" and entry["metadata_json_path"] == f"maps/{key}.json",
             "invalid map path")
        meta, geometry = validate_map(directory / "maps" / f"{key}.simmap", 2, entry)
        need(entry["crc64_v2"] == meta["crc64"], "manifest CRC64 mismatch")
        for field, group in (("flag_count", "flags"), ("building_count", "buildings"),
                             ("static_count", "static_geometry")):
            need(type(entry[field]) is int and entry[field] == len(meta[group]), f"manifest {field} mismatch")

        # 在空目录里单独烘焙时，旧版路径仍可保留，但不能伪造旧文件的校验值。
        old = entry["legacy_v1_path"]
        need(isinstance(old, str) and (not old or re.fullmatch(r"[a-z0-9_-]{1,64}\.simmap", old)),
             "invalid legacy_v1_path")
        if key == "rotterdam_greybox":
            need(old == "rotterdam_greybox.simmap" and len(meta["static_geometry"]) == 17,
                 "missing Rotterdam legacy path or geometry")
            # 即使单独烘焙到空目录，也能凭冻结的旧版校验值发现碰撞数据变化。
            need(crc64(geometry) == 0x1220A8A3B0313EAC, "Rotterdam v1 geometry CRC64 mismatch")
        crc = ""
        if old in legacy:
            old_meta, old_geometry = legacy[old]
            crc = old_meta["crc64"]
            if key == "rotterdam_greybox":
                need(geometry == old_geometry, "v2 geometry differs from Rotterdam v1 payload")
                need(meta["flags"] == old_meta["flags"] and meta["spawns"] == old_meta["spawns"],
                     "Rotterdam flags/spawn zones changed")
        need(entry["crc64_v1"] == crc, "manifest legacy CRC64 mismatch")
    need(doc["default_map_id"] in ids, "unknown default_map_id")
    for suffix in (".simmap", ".json"):
        actual = {p.name for p in (directory / "maps").glob("*" + suffix)}
        need(actual == {key + suffix for key in ids}, f"unlisted or missing maps/*{suffix}")
    print(f"PASS maps_manifest.json: {len(ids)} maps, {len(modes)} modes, 2 factions")


# 先用已知答案验证 CRC 算法，再把目录中的地图和动画逐一检查。整个过程只读文件，首个错误会使退出码变成 1。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        need(crc64(b"123456789") == 0x6C40DF5F0B497347, "CRC64 self-check failed")
        directory = args.directory
        maps, anims = sorted(directory.glob("*.simmap")), sorted(directory.glob("*.simanim"))
        # 两参数命令只生成旧资源，--content 也能写进空目录。只要出现一项新产物，就必须检查整套新产物。
        content_files = ("maps", "maps_manifest.json", "weapons.simwep", "weapons_catalog.json",
                         "modes_catalog.json", "factions_catalog.json", "gadgets_catalog.json", "perks_catalog.json")
        has_content = any((directory / name).exists() for name in content_files)
        # 单独烘焙内容包时，旧版可能没有动画，新版会补一份完整动画。带旧地图的目录继续按原规则检查。
        if maps or (directory / "rotterdam_greybox.json").exists() or not has_content:
            need(maps and anims, "no SMAP/SANM assets")
        elif anims:
            need(any(path.stem == "bf_tactical" for path in anims), "missing bf_tactical.simanim")
        if any(path.stem == "rotterdam_greybox" for path in maps):
            need(any(path.stem == "bf_tactical" for path in anims), "missing bf_tactical.simanim")
            if has_content:
                need(any(path.stem == "bf_tactical_legacy" for path in anims), "missing bf_tactical_legacy.simanim")
        legacy_maps = {path.name: validate_map(path) for path in maps}
        # 同名的完整版和旧版都存在时，再比较共有动作的每根胶囊数据。这可发现单独看两份文件时格式都合法、内容却不一致的情况。
        all_poses = {path.stem: validate_anim(path) for path in anims}
        for name, legacy in all_poses.items():
            if name.endswith("_legacy") and name[:-7] in all_poses:
                full = all_poses[name[:-7]]
                need(legacy == [full[i] for i in (0, 1, 2, 3, 6)], "legacy export differs from full action data")
        if has_content:
            weapon_count = validate_weapons(directory)
            modes = validate_modes(directory)
            validate_factions(directory, weapon_count)
            validate_loadouts(directory)
            validate_manifest(directory, modes, legacy_maps)
        print("PASS: all cooked assets validated")
        return 0
    except (OSError, ValueError, KeyError, TypeError, struct.error, IndexError, OverflowError, RecursionError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
