// 每帧先决定相机的位置，再画不透明的地形和角色，最后叠加粒子与烟雾。
#include "viewer_world_render.hpp"
#include "viewer_state.hpp"
#include "sim/ballistics.hpp"
#include "sim/sim_anim_library.hpp"
#include <raymath.h>
#include <rlgl.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

namespace viewer {

// 每条消息只会发布一次。闪光原地缩小，火花沿不同方向飞出后在重力下回落。
void EmitParticles(ViewerFeedback& feedback, const SimFxEvent& event, bool local_ads) {
    const Vector3 pos{event.pos[0], event.pos[1], event.pos[2]};
    const Vector3 normal{event.normal[0], event.normal[1], event.normal[2]};
    const auto emit = [&](Vector3 start, Vector3 velocity, Color color, float size, float gravity, float lifetime) {
        auto& particle = feedback.particles[feedback.next_particle];
        particle = {start, velocity, color, size, gravity, lifetime, 0};
        feedback.next_particle = (feedback.next_particle + 1) % feedback.particles.size();
    };
    // 枪口消息给出的是朝向，碰撞消息给出的是表面法线。稍稍向外移，避免火花完全埋进墙里。
    if (event.fx_type == SIM_FX_MUZZLE_FLASH) {
        // 本机开镜时，眼睛和事件起点几乎重合。把光球略微下移，避免放大后遮满瞄准镜。
        auto start = Vector3Add(pos, Vector3Scale(normal, .48f));
        if (local_ads) start.y -= .09f;
        emit(start, {}, GOLD, local_ads ? .04f : .12f, 0, .065f);
        return;
    }
    const bool collapse = event.fx_type == SIM_FX_BUILDING_BREAK;
    const bool hit = event.fx_type == SIM_FX_IMPACT_PLAYER;
    if (!collapse && !hit && event.fx_type != SIM_FX_IMPACT_WORLD) return;
    const auto center = Vector3Add(pos, Vector3Scale(normal, .04f));
    if (collapse) emit(center, {0, 1.f, 0}, ORANGE, 1.1f, 0, .28f);
    const int count = collapse ? 12 : hit ? 4 : 7;
    for (int i = 0; i < count; ++i) {
        const float angle = kTurn * i / count;
        const float speed = collapse ? 4.f : hit ? 1.f : 2.f;
        Vector3 direction{std::cos(angle), .4f + .35f * (i % 3), std::sin(angle)};
        direction = Vector3Add(direction, Vector3Scale(normal, 1.1f));
        emit(center, Vector3Scale(direction, speed), hit ? SKYBLUE : i % 2 ? GOLD : ORANGE,
             collapse ? .12f : .046f, 12.f, collapse ? .58f : hit ? .15f : .27f);
    }
}

// 与核心的烟区容量一致。优先复用空位，全满时才替换最早消散的一团。
void AddSmoke(ViewerFeedback& feedback, Vector3 position) {
    const auto slot = std::min_element(feedback.smoke.begin(), feedback.smoke.end(),
        [](const SmokeCloud& a, const SmokeCloud& b) { return a.seconds < b.seconds; });
    *slot = {position, SmokeCloud::lifetime};
}

// dt 来自模拟推进时间，离线打开菜单时传入零，烟雾和火花也一起暂停。
void UpdateParticles(ViewerFeedback& feedback, float dt) {
    for (auto& particle : feedback.particles)
        if (particle.age < particle.lifetime) particle.age += dt;
    for (auto& cloud : feedback.smoke)
        cloud.seconds = std::max(0.f, cloud.seconds - dt);
}

// 地图只保存凸包的点，没有提供面和边。每个面按从外侧看逆时针的顺序记下边界，
// 这样画三角形时背面剔除的方向正确，画线时也不会把三角形内部的对角线画出来。
struct HullFace {
    std::uint32_t mask{};
    Vector3 normal{};
    std::vector<Vector3> corners;
};

struct ScenePiece {
    Vector3 center{}, half{};
    float rotation{}, cosine{}, sine{};
    int building = -1, piece = -1; // 楼号为 -1 表示不可破坏的场景几何。
    std::vector<HullFace> faces;

    bool Visible(const SimRenderView& view) const {
        return building < 0 || (unsigned(building) < view.building_count &&
                                ((view.building_alive_masks[building] >> piece) & 1u));
    }
};

static Vector3 ToVector(bf_format::Vec3 p) { return {p.x, p.y, p.z}; }

// 在面上选两条垂直的轴，把共面的点投到一张“纸”上。按横坐标排序后，
// 沿上下两边各走一遍，遇到向内转弯或三点共线就去掉中间点，只保留最外圈。
static std::vector<Vector3> FaceBoundary(const bf_format::SmapGeometry& part, Vector3 normal, std::uint32_t mask) {
    struct Point { float x, y; Vector3 pos; };
    const auto u = Vector3Normalize(Vector3Perpendicular(normal));
    const auto v = Vector3CrossProduct(normal, u);
    std::array<Point, bf_format::kMaxHullVertices> points;
    int n = 0;
    for (; mask; mask &= mask - 1) {
        const auto p = ToVector(part.vertices[std::countr_zero(mask)]);
        points[n++] = {Vector3DotProduct(u, p), Vector3DotProduct(v, p), p};
    }
    std::sort(points.begin(), points.begin() + n, [](const Point& a, const Point& b) {
        return a.x < b.x || (a.x == b.x && a.y < b.y);
    });
    std::array<Point, 2 * bf_format::kMaxHullVertices> ring;
    int size = 0;
    const auto add = [&](const Point& p, int base) {
        while (size >= base + 2) {
            const auto& a = ring[size-2];
            const auto& b = ring[size-1];
            if ((b.x-a.x)*(p.y-a.y) > (b.y-a.y)*(p.x-a.x)) break;
            --size;
        }
        ring[size++] = p;
    };
    for (int i = 0; i < n; ++i) add(points[i], 0);
    const int end = size - 1;
    for (int i = n - 2; i >= 0; --i) add(points[i], end);
    std::vector<Vector3> corners;
    corners.reserve(n);
    // 最后一项回到了起点，省略它，绘制时再连接末端和起点。
    for (int i = 0; i + 1 < size; ++i) corners.push_back(ring[i].pos);
    return corners;
}

// 任取三个不共线的顶点确定平面。若其余点落在两侧，说明这个平面切进了实体内部。
// 同一面可能由很多组三点找到，按共面顶点编号去重，每个多边形只构造一次。
static void BuildHull(const bf_format::SmapGeometry& part, ScenePiece& out) {
    static_assert(bf_format::kMaxHullVertices <= 32);
    const unsigned n = part.vertex_count;
    float scale = 1.f;
    for (unsigned i = 0; i < n; ++i) {
        const auto p = part.vertices[i];
        out.half.x = std::max(out.half.x, std::abs(p.x));
        out.half.y = std::max(out.half.y, std::abs(p.y));
        out.half.z = std::max(out.half.z, std::abs(p.z));
        scale = std::max({scale, out.half.x, out.half.y, out.half.z});
    }
    const float epsilon = scale * 1.e-6f;
    for (unsigned a = 0; a + 2 < n; ++a) {
        const auto p = ToVector(part.vertices[a]);
        for (unsigned b = a + 1; b + 1 < n; ++b) {
            const auto ab = Vector3Subtract(ToVector(part.vertices[b]), p);
            for (unsigned c = b + 1; c < n; ++c) {
                const auto ac = Vector3Subtract(ToVector(part.vertices[c]), p);
                auto normal = Vector3CrossProduct(ab, ac);
                const float length = Vector3Length(normal);
                if (length <= epsilon * epsilon) continue;
                normal = Vector3Scale(normal, 1.f / length);
                bool positive = false, negative = false;
                std::uint32_t mask = 0;
                for (unsigned i = 0; i < n; ++i) {
                    const float d = Vector3DotProduct(normal, Vector3Subtract(ToVector(part.vertices[i]), p));
                    if (d > epsilon) positive = true;
                    else if (d < -epsilon) negative = true;
                    else mask |= UINT32_C(1) << i;
                    if (positive && negative) break;
                }
                if (positive == negative || std::popcount(mask) < 3) continue;
                if (std::any_of(out.faces.begin(), out.faces.end(),
                                [mask](const HullFace& f) { return f.mask == mask; })) continue;
                if (positive) normal = Vector3Negate(normal);
                auto boundary = FaceBoundary(part, normal, mask);
                if (boundary.size() >= 3) out.faces.push_back({mask, normal, std::move(boundary)});
            }
        }
    }
}

// 只在换图时生成面片和三角函数值。建筑倒塌只影响是否可见，无需重新计算形状。
struct SceneGeometry {
    std::vector<ScenePiece> pieces;

    explicit SceneGeometry(const bf_format::SmapData& map) {
        std::size_t count = map.geometry_count;
        for (std::size_t i = 0; i < map.building_count; ++i) count += map.buildings[i].piece_count;
        pieces.reserve(count);
        auto append = [&](const bf_format::SmapGeometry& part, int building, int index) {
            auto& piece = pieces.emplace_back();
            piece.building = building;
            piece.piece = index;
            piece.center = ToVector(part.box.center);
            piece.half = ToVector(part.box.half_extent);
            piece.rotation = part.box.rotation_z_degrees;
            piece.cosine = std::cos(piece.rotation * DEG2RAD);
            piece.sine = std::sin(piece.rotation * DEG2RAD);
            if (part.vertex_count >= 4) {
                BuildHull(part, piece);
                // 所有点共线或共面时不存在三维实体，不能凭空造一个盒子挡住相机。
                if (piece.faces.empty()) pieces.pop_back();
            }
        };
        for (std::size_t i = 0; i < map.geometry_count; ++i) append(map.geometry[i], -1, -1);
        for (std::size_t b = 0; b < map.building_count; ++b)
            for (int i = 0; i < map.buildings[b].piece_count; ++i)
                append(map.buildings[b].pieces[i], int(b), i);
    }
};

static const SceneGeometry& Geometry(const Viewer& v) {
    auto& cache = v.feedback.scene;
    if (!cache) cache = std::make_shared<SceneGeometry>(v.game->cooked);
    return *cache;
}

// 把射线逆向旋转到构件的局部坐标系。每个面把空间分成内外两半，逐面缩短射线位于
// 内侧的区间。入口超过出口就是没碰到。斜坡也按真实面裁剪，坡顶上方能正常通过。
static float TraceScene(const Viewer& v, const SimRenderView& view, Ray ray, float limit, Vector3* normal) {
    if (ray.direction.y < -.0001f && ray.position.y > 0)
        limit = std::min(limit, -ray.position.y / ray.direction.y);
    for (const auto& piece : Geometry(v).pieces) {
        if (!piece.Visible(view)) continue;
        const auto delta = Vector3Subtract(ray.position, piece.center);
        const float c = piece.cosine, s = piece.sine;
        const auto h = piece.half;
        // 地面投影的射线是竖直的，先用外框排除远处物体。
        if (normal && (std::abs(delta.z) > h.z || std::abs(delta.x) > std::abs(c*h.x) + std::abs(s*h.y))) continue;
        const auto local = [&](Vector3 p) { return Vector3{p.x*c + p.y*s, p.y*c - p.x*s, p.z}; };
        const auto p = local(delta);
        const auto d = local(ray.direction);
        float near_dist = 0, far_dist = limit;
        Vector3 surface{0, 1, 0};
        const auto clip = [&](Vector3 outward, float plane) {
            const float pos = Vector3DotProduct(outward, p) - plane;
            const float dir = Vector3DotProduct(outward, d);
            if (std::abs(dir) < .000001f) return pos <= 0;
            const float distance = -pos / dir;
            if (dir > 0) far_dist = std::min(far_dist, distance);
            else if (distance > near_dist) { near_dist = distance; surface = outward; }
            return near_dist <= far_dist;
        };
        if (piece.faces.empty()) {
            if (!clip({1,0,0},h.x) || !clip({-1,0,0},h.x) ||
                !clip({0,1,0},h.y) || !clip({0,-1,0},h.y) ||
                !clip({0,0,1},h.z) || !clip({0,0,-1},h.z)) continue;
        } else if (!std::all_of(piece.faces.begin(), piece.faces.end(), [&](const HullFace& face) {
            return clip(face.normal, Vector3DotProduct(face.normal, face.corners[0]));
        })) continue;
        limit = near_dist;
        if (normal) *normal = {surface.x*c - surface.y*s, surface.x*s + surface.y*c, surface.z};
    }
    return limit;
}

float SceneDistance(const Viewer& v, const SimRenderView& view, Ray ray, float limit) {
    return TraceScene(v, view, ray, limit, nullptr);
}

// 设置页指定基础倍率。不同类别只调整本地镜头，切换装备时也让倍率逐渐变化。
static float ZoomScale(const viewer_ui::ViewerWeapon& item) {
    if (item.category == "sniper") return 2.5f;
    if (item.category == "launcher") return 1.35f;
    if (item.category == "smg") return .82f;
    if (item.category == "lmg") return 1.1f;
    return 1.f;
}

static Camera3D MakeCamera(Viewer& v, const MatchFrame& frame, bool ads) {
    const auto& [yaw, pitch, distance] = v.orbit;
    const auto& settings = v.menu.settings;
    auto& motion = v.motion;
    const float dt = std::min(GetFrameTime(), .1f);
    const float target = ads ? settings.ads_zoom * ZoomScale(v.content.Weapon(v.hud.weapon)) : 1.f;
    // 以秒为单位推进，60 帧和 144 帧下手感一致。开镜和松开右键都按相同曲线过渡。
    const float blend = 1.f - std::exp(-24.f * dt);
    motion.ads = Lerp(motion.ads, ads ? 1.f : 0.f, blend);
    motion.zoom = Lerp(motion.zoom, target, blend);
    if (motion.ads < .005f && !ads) { motion.ads = 0; motion.zoom = 1; }
    if (motion.ads > .995f && ads) motion.ads = 1;

    const auto stance = v.hud.stance;
    const bool low = stance == SIM_STANCE_CROUCH || stance == SIM_STANCE_CROUCH_SPRINT || stance == SIM_STANCE_SLIDE;
    const float height = low ? sim::kCrouchedMuzzleHeight : sim::kStandingMuzzleHeight;
    const auto feet = FromSoA(frame.view.camera_pos);
    const Vector3 pivot{feet.x, feet.y + Lerp(.9f, height, motion.ads), feet.z};
    const float tilt = Lerp(-pitch, v.orbit.AimPitch(), motion.ads);
    const Vector3 forward{std::sin(yaw)*std::cos(tilt), std::sin(tilt), std::cos(yaw)*std::cos(tilt)};
    const auto back = Vector3Negate(forward);
    const float desired = distance * (1 - motion.ads);
    // 镜头留出少量安全距离，保证靠近墙面时近裁剪面也在角色一侧。
    const float obstacle = SceneDistance(v, frame.view, {pivot, back}, desired + .18f);
    const float actual = std::max(0.f, obstacle - .18f);
    Camera3D camera{};
    camera.up = {0, 1, 0};
    camera.fovy = 2.f * std::atan(std::tan(settings.fov * DEG2RAD * .5f) / motion.zoom) * RAD2DEG;
    camera.projection = CAMERA_PERSPECTIVE;
    camera.position = Vector3Add(pivot, Vector3Scale(back, actual));
    camera.target = Vector3Add(camera.position, Vector3Scale(forward, std::max(1.f, actual)));
    return camera;
}

// 阵亡时从倒地位置看向击杀者。没有收到对方位置时沿用原来的第三人称镜头。
// 只移动 Raylib 的相机，不改角色的坐标或朝向，恢复战斗时还能用原来的鼠标视角。
static Camera3D DeploymentCamera(const Viewer& v, Camera3D camera) {
    const auto& dep = v.display.deploy;
    const Vector3 delta = Vector3Subtract(dep.attacker.value_or(dep.fallen), dep.fallen);
    if (dep.attacker && std::hypot(delta.x, delta.z) > .1f) {
        const auto forward = Vector3Normalize({delta.x, 0, delta.z});
        camera.position = Vector3Subtract(dep.fallen, Vector3Scale(forward, 2.5f));
        camera.position.y += 1.4f;
        camera.target = Vector3Add(*dep.attacker, {0, 1, 0});
    }
    if (dep.phase == viewer_ui::DeployPhase::Killcam) return camera;

    // 以地图半径决定拉高的距离。镜头略微倾斜，避免视线和竖直向上的 up 完全重合。
    const auto bounds = viewer_ui::BattlefieldBounds(v.game->cooked, v.hud, {dep.fallen.x, dep.fallen.z});
    const Vector3 center{bounds.origin.x, 0, bounds.origin.y};
    const float height = std::max(32.f, 2.f * bounds.range);
    // 用平滑曲线让镜头起步和停下时都慢一些。
    const float t = dep.LiftProgress();
    const float blend = t * t * (3 - 2 * t);
    // 起点可能朝着地图背面。沿较短的角度转向正前方，保持水平距离大于零，
    // 这样相机不会从目标正上方穿过，画面也不会突然翻转半圈。
    const auto offset = Vector3Subtract(camera.position, camera.target);
    const float yaw = std::atan2(-offset.x, -offset.z) * (1 - blend);
    const float radius = Lerp(std::hypot(offset.x, offset.z), .32f * height, blend);
    camera.target = Vector3Lerp(camera.target, center, blend);
    camera.position = Vector3Add(camera.target, {-radius * std::sin(yaw), Lerp(offset.y, height, blend),
                                                 -radius * std::cos(yaw)});
    camera.fovy = Lerp(camera.fovy, 55.f, blend);
    return camera;
}

// 地图给的是从中心到边的距离，画方盒时要乘二。保存、还原变换矩阵，避免下一块跟着这一块旋转。
static void DrawSceneBox(Vector3 center, Vector3 half, float rotation, Color color) {
    rlPushMatrix();
    rlTranslatef(center.x, center.y, center.z);
    if (rotation != 0) rlRotatef(rotation, 0, 0, 1);
    const Vector3 size{2 * half.x, 2 * half.y, 2 * half.z};
    DrawCubeV({0, 0, 0}, size, color);
    DrawCubeWiresV({0, 0, 0}, size, DARKGRAY);
    rlPopMatrix();
}

// 凸包的顶点是相对中心的偏移，先平移一次。面向天空的坡面略亮，侧面较暗。
// 每个凸多边形从首点展开为一组三角形，轮廓只连相邻顶点。
static void DrawHull(const ScenePiece& piece, Color tint) {
    rlPushMatrix();
    rlTranslatef(piece.center.x, piece.center.y, piece.center.z);
    for (const auto& face : piece.faces) {
        const auto& p = face.corners;
        const auto color = ColorBrightness(tint, .18f * face.normal.y - .09f * face.normal.x - .08f);
        for (std::size_t j = 2; j < p.size(); ++j) DrawTriangle3D(p[0], p[j-1], p[j], color);
    }
    for (const auto& face : piece.faces) {
        const auto& p = face.corners;
        for (std::size_t j = 0; j < p.size(); ++j) DrawLine3D(p[j], p[(j+1) % p.size()], DARKGRAY);
    }
    rlPopMatrix();
}

// 原地把一块墙分成几块小砖。初始位置和大小由原构件决定，分开后再下落、触地、淡出。
static void DrawDebris(const ScenePiece& box, float left, Color tint) {
    const float t = ViewerFeedback::fragment_lifetime - left;
    const auto p = box.center;
    const auto half = box.half;
    const auto angle = box.rotation;
    const float c = box.cosine, s = box.sine;
    const float fade = std::min(1.f, left * 3.f);
    // 沿较宽的一边切三列，再分上下两层。薄墙和立柱都能保持原有轮廓。
    const bool along_x = half.x >= half.z;
    const Vector3 size{half.x * (along_x ? .61f : 1.8f), half.y * .9f, half.z * (along_x ? 1.8f : .61f)};
    for (int col = -1; col <= 1; ++col) {
        for (int row : {-1, 1}) {
            const float dx = along_x ? col * half.x * .66f : 0, dy = row * half.y * .5f;
            const float dz = along_x ? 0 : col * half.z * .66f;
            const float side = (col == 0 ? -row : row) * (.7f + .35f * std::abs(col));
            const float x = p.x + c*dx - s*dy + (along_x ? col : side) * t;
            const float z = p.z + dz + (along_x ? side : col) * t;
            const float y = p.y + s*dx + c*dy + (1.1f + .5f*row)*t - 6.5f*t*t;
            rlPushMatrix();
            rlTranslatef(x, std::max(size.y * .5f, y), z);
            rlRotatef(angle + side*t*120, 0, 1, .4f);
            DrawCubeV({}, size, Fade(row > 0 ? tint : ColorBrightness(tint, -.2f), fade));
            rlPopMatrix();
        }
    }
}

// 地图中每栋建筑的存活掩码与碎块倒计时共用下标。若回滚使墙恢复，马上停画对应的碎块。
static void DrawCooked(const Viewer& v, const SimRenderView& view, bool harbor) {
    const auto& game = *v.game;
    const auto& feedback = v.feedback;
    const auto ground = harbor ? Color{112, 135, 146, 255} : Color{196, 193, 161, 255};
    const auto stone = harbor ? Color{160, 174, 179, 255} : Color{218, 208, 183, 255};
    const auto wall = game.config.test_scene ? Color{26, 178, 189, 255} :
                      harbor ? Color{99, 140, 154, 255} : Color{152, 134, 102, 255};
    DrawPlane({0,-.025f,0}, {480,480}, ground);
    // 烘焙地坪常比零高度高一厘米。调试网格略微抬高，避免远处两层几乎重合时闪烁。
    if (game.config.test_scene || v.menu.settings.debug) {
        rlPushMatrix();
        rlTranslatef(0, .045f, 0);
        DrawGrid(90, 1);
        rlPopMatrix();
    }
    for (const auto& piece : Geometry(v).pieces) {
        if (!piece.Visible(view)) {
            const float left = feedback.fragment_seconds[piece.building][piece.piece];
            if (left > 0) DrawDebris(piece, left, wall);
            continue;
        }
        const bool floor = piece.center.y + piece.half.y <= .05f;
        const auto color = piece.building >= 0 ? wall : floor ? ground : stone;
        if (!piece.faces.empty()) DrawHull(piece, color);
        else DrawSceneBox(piece.center, piece.half, piece.rotation, color);
    }
}

// 场景中的柱子和圆环是占领点标记，颜色取自 HUD 快照中的归属方。
static void DrawFlags(const SimMatchHudState& hud, const ViewerContent& content, const SimMapInfo& map,
                      const TacticalDisplay& display) {
    for (unsigned i = 0; i < hud.flag_count; ++i) {
        const auto& flag = hud.flags[i];
        const Color color = viewer_ui::FactionColor(content, flag.owner);
        const Vector3 center{flag.center[0], flag.center[1] + .04f, flag.center[2]};
        DrawCylinder(center, .16f, .16f, 7, 12, Fade(color, .6f));
        // 老图没有单独记录半径，仍按原来的 6 米显示。
        const float radius = i < map.flag_count ? map.flag_radii[i] : 6.f;
        DrawCircle3D(center, radius, {1, 0, 0}, 90, color);
        DrawCylinderWires(center, radius, radius, .04f, 32, color);
        // 轮盘选中的据点多一圈从内向外移动的亮环，和小地图标记使用同一个截止时刻。
        const double now = GetTime();
        if (display.Ordered(i, now)) {
            const float pulse = float(now - std::floor(now));
            const float r = radius * (.48f + .5f * pulse);
            const auto signal = display.defending ? viewer_ui::hud_squad : viewer_ui::frost::amber;
            DrawCylinderWires(center, r, r, .16f, 48, Fade(signal, 1.f - .6f * pulse));
        }
    }
}

// 围绕核心给出的落点叠加多层雾团。最外层半径 6 米，刚落地时扩张，最后一秒消散。
// 关闭背面剔除后从烟区内部也能看到雾，不会一走进球壳就突然恢复清晰。
static void DrawSmoke(const ViewerFeedback& feedback) {
    bool drawing = false;
    for (const auto& cloud : feedback.smoke) {
        if (cloud.seconds <= 0) continue;
        if (!drawing) {
            rlDrawRenderBatchActive();
            rlDisableBackfaceCulling();
            drawing = true;
        }
        const float age = SmokeCloud::lifetime - cloud.seconds;
        const float growth = std::min(1.f, .12f + 1.8f*age);
        const float opacity = std::min(1.f, cloud.seconds);
        constexpr Color mist{186, 193, 191, 255};
        DrawSphereEx(cloud.center, 6.f*growth, 8, 12, Fade(mist, .14f*opacity));
        for (unsigned i = 0; i < 9; ++i) {
            const float angle = i * 2.4f + age * .12f;
            const float r = i == 0 ? 0 : 2.65f * growth;
            const float up = (1.1f + .6f * std::sin(i + age * .85f)) * growth;
            const Vector3 pos = Vector3Add(cloud.center, {r * std::cos(angle), up, r * std::sin(angle)});
            const float radius = growth * (i == 0 ? 3.8f : 2.6f + .23f * std::cos(angle * 3));
            DrawSphereEx(pos, radius, 6, 10, Fade(mist, opacity * .28f));
        }
    }
    if (drawing) {
        rlDrawRenderBatchActive();
        rlEnableBackfaceCulling();
    }
}

// 粒子只影响画面。保留深度测试让墙挡住火花，关闭深度写入让半透明光团能相互叠加。
static void DrawParticles(const ViewerFeedback& feedback) {
    rlDrawRenderBatchActive();
    rlDisableDepthMask();
    for (const auto& p : feedback.particles) {
        if (p.age >= p.lifetime) continue;
        const float alpha = 1.f - p.age / p.lifetime;
        auto pos = Vector3Add(p.origin, Vector3Scale(p.velocity, p.age));
        pos.y -= .5f * p.gravity * p.age * p.age;
        const float size = p.radius * std::sqrt(alpha);
        if (p.radius >= .1f) DrawSphereEx(pos, size * 1.65f, 5, 8, Fade(p.color, alpha * .3f));
        DrawSphereEx(pos, size, 4, 6, Fade(p.color, alpha));
        if (p.radius >= .1f) DrawSphereEx(pos, size * .48f, 4, 6, Fade(RAYWHITE, alpha));
    }
    DrawSmoke(feedback);
    rlDrawRenderBatchActive();
    rlEnableDepthMask();
}

// 胶囊总高度包括上下两个半球和中间直段。蹲伏时先从总高度的一半减去半径，才得到绘制接口需要的半段长度。
static float CapsuleHalfHeight(const sim::WorldConfig& config, bool crouched) {
    return crouched ? 0.5f * sim::kCrouchedCapsuleHeight - config.capsule_radius : config.capsule_half_height;
}

static void DrawAuthority(sim::Vec3 authority, bool crouched, const sim::WorldConfig& config) {
    const Vector3 bottom{authority.x, authority.y + config.capsule_radius, authority.z};
    const Vector3 top{bottom.x, bottom.y + 2 * CapsuleHalfHeight(config, crouched), bottom.z};
    // 红色胶囊保留场景深度测试，关闭其深度写入，让重叠时的绿色线框可见。
    rlDrawRenderBatchActive();
    rlDisableDepthMask();
    DrawCapsule(bottom, top, config.capsule_radius, 12, 8, Fade(RED, 0.35f));
    rlDrawRenderBatchActive();
    rlEnableDepthMask();
}

// 从脚下向下探测，取真实表面的法线。圆环落在斜坡时也会随坡倾斜，跳得越高影子越淡。
static void DrawGroundShadow(const Viewer& v, const SimRenderView& view, Vector3 feet, Color tint) {
    const Ray down{{feet.x, feet.y + .15f, feet.z}, {0,-1,0}};
    Vector3 normal{0,1,0};
    const float distance = TraceScene(v, view, down, 3.f, &normal);
    if (distance >= 3.f || normal.y < .2f) return;
    const auto base = Vector3Add({feet.x, down.position.y - distance, feet.z}, Vector3Scale(normal, .015f));
    const auto u = Vector3Scale(Vector3Normalize(Vector3Perpendicular(normal)), .43f);
    const auto w = Vector3CrossProduct(normal, u);
    const float opacity = 1.f - distance / 3.f;
    auto last = Vector3Add(base, u);
    for (int i = 1; i <= 16; ++i) {
        const float a = i * kTurn / 16;
        const auto point = Vector3Add(base, Vector3Add(Vector3Scale(u, std::cos(a)), Vector3Scale(w, std::sin(a))));
        DrawTriangle3D(base, last, point, Fade(BLACK, .32f*opacity));
        DrawLine3D(last, point, Fade(tint, .8f*opacity));
        last = point;
    }
}

// 人物原点在两脚之间。躯干跟随水平朝向，持械手臂再按视线单独俯仰。
// 使用阵营目录里的制服色、识别色和信号色，背对玩家时也能从背包条纹认出队伍。
static void DrawSoldier(const SimRenderView& view, unsigned i, Vector3 feet, float height,
                        const viewer_ui::ViewerFaction& team, Color tint) {
    const auto* q = view.player_quaternions + 4*i;
    const auto forward = Vector3RotateByQuaternion({0,0,1}, {q[0],q[1],q[2],q[3]});
    const auto anim = sim::AnimId(view.player_anim_ids[i]);
    const bool moving = anim == sim::AnimId::Run || anim == sim::AnimId::CrouchWalk;
    const float swing = moving ? std::sin(view.local_pred_tick * .22f + view.player_slot_ids[i]) : 0;
    const bool low = view.player_stances[i] != 0;
    const float hips = low ? .42f : .86f;
    const float shoulders = height - .41f;
    const auto cloth = team.uniform_rgb;
    const auto pack = ColorBrightness(cloth, -.28f);
    constexpr Color dark{32,37,43,255};
    rlPushMatrix();
    rlTranslatef(feet.x, feet.y, feet.z);
    rlRotatef(std::atan2(forward.x, forward.z) * RAD2DEG, 0, 1, 0);
    for (int side : {-1, 1}) {
        const float stride = side * (.07f + swing * (low ? .09f : .2f));
        const Vector3 knee{side * .14f, hips * .54f, (low ? .23f : .06f) + stride * .55f};
        const Vector3 ankle{side * .15f, .1f + .08f * std::max(0.f, side * swing), stride};
        DrawCylinderEx({side * .11f, hips, 0}, knee, .115f, .09f, 6, cloth);
        DrawCylinderEx(knee, ankle, .095f, .075f, 6, pack);
        DrawCubeV(Vector3Add(ankle, {0,-.025f,.04f}), {.17f,.15f,.28f}, dark);
    }
    const float torso = shoulders - hips;
    DrawCubeV({0, hips + torso * .5f, 0}, {.44f, torso + .15f, .28f}, cloth);
    DrawCubeV({0, hips + .05f, 0}, {.47f, .09f, .32f}, dark);
    DrawCubeV({0, shoulders - .12f, -.18f}, {.36f, .37f, .17f}, pack);
    DrawCubeV({0, shoulders - .06f, -.27f}, {.33f, .07f, .02f}, tint);
    DrawCubeV({0, shoulders + .19f, .025f}, {.23f, .26f, .225f}, dark);
    DrawSphereEx({0, height - .155f, .015f}, .16f, 5, 8, team.accent_rgb);
    DrawCylinder({0, height - .18f, .03f}, .17f, .18f, .052f, 10, cloth);
    DrawCubeV({0, height - .215f, .14f}, {.23f, .05f, .03f}, team.signal_rgb);

    // 深色轮廓伸出双手，让远处的玩家也能看出角色朝向。
    rlTranslatef(0, shoulders, 0);
    rlRotatef(-std::asin(std::clamp(forward.y, -1.f, 1.f)) * RAD2DEG, 1, 0, 0);
    for (int side : {-1,1}) {
        const Vector3 elbow{side * .25f, -.21f, .18f};
        const Vector3 hand{.075f, -.045f, side > 0 ? .27f : .47f};
        DrawCylinderEx({side * .21f, 0, 0}, elbow, .105f, .08f, 6, team.accent_rgb);
        DrawCylinderEx(elbow, hand, .078f, .055f, 6, cloth);
    }
    DrawCubeV({.085f,.015f,.35f}, {.1f,.105f,.55f}, dark);
    DrawCubeV({.085f,.015f,.75f}, {.055f,.055f,.26f}, dark);
    DrawCubeV({.085f,.09f,.33f}, {.06f,.055f,.14f}, pack);
    rlPopMatrix();
}

// 返回本机姿态供准星定位。开镜时隐藏自己，镜头被墙推近时隐藏包住镜头的模型。
// 靶场和调试模式仍画原来的胶囊线框，便于和红色的权威位置对照。
static bool DrawPlayers(const Viewer& v, const MatchFrame& frame, Vector3 camera, bool ads) {
    const auto& game = *v.game;
    const auto& view = frame.view;
    const float radius = game.config.capsule_radius;
    bool local_crouched = false;
    for (unsigned i = 0; i < view.active_player_count; ++i) {
        const unsigned slot = view.player_slot_ids[i];
        const bool local = int(slot) == frame.local_slot;
        const bool crouched = view.player_stances[i] != 0;
        if (local) local_crouched = crouched;
        if ((local && ads) || (frame.tactical && !view.player_health[i])) continue;
        const auto p = view.player_positions + 3*i;
        const Vector3 feet{p[0], p[1], p[2]};
        const float height = 2 * (radius + CapsuleHalfHeight(game.config, crouched));
        if (std::hypot(camera.x-feet.x, camera.z-feet.z) < radius + .08f &&
            camera.y >= feet.y - .08f && camera.y <= feet.y + height + .08f) continue;
        const auto& team = v.content.Faction(game.teams.Team(slot));
        const auto tint = frame.tactical ? viewer_ui::PlayerColor(v.content, game.teams, frame.local_slot, slot)
                                         : local ? LIME : RED;
        DrawGroundShadow(v, view, feet, tint);
        DrawSoldier(view, i, feet, height, team, tint);
        if (!frame.tactical || v.menu.settings.debug) {
            const auto bottom = Vector3Add(feet, {0, radius, 0});
            const auto top = Vector3Add(feet, {0, height-radius, 0});
            DrawCapsuleWires(bottom, top, radius, 12, 8, local ? LIME : tint);
        }
        if (frame.tactical && !local && game.teams.Team(slot) == game.teams.Team(frame.local_slot)) {
            const Vector3 left{feet.x - .24f, feet.y + height + .1f, feet.z};
            DrawLine3D(left, Vector3Add(left, {.48f,0,0}), DARKGRAY);
            DrawLine3D(left, Vector3Add(left, {.0048f * view.player_health[i],0,0}), tint);
        }
    }
    return local_crouched;
}

// 用相邻两次位置画出一小段轨迹。若两端重合就没有线段可画；这个函数只读取当前视图，无需推进物理。
static void DrawProjectiles(const SimRenderView& view) {
    for (std::size_t i = 0; i < view.active_projectile_count; ++i) {
        const auto from = FromSoA(view.projectile_prev_pos + 3 * i);
        const auto to = FromSoA(view.projectile_positions + 3 * i);
        if (from.x != to.x || from.y != to.y || from.z != to.z) {
            DrawCylinderEx({from.x, from.y, from.z}, {to.x, to.y, to.z}, 0.014f, 0.028f, 5, GOLD);
        }
    }
}

// 从角色当前视线选定一个空间点，再投影到屏幕得到准星。因此第三人称镜头偏离角色时，准星也不一定在窗口正中。
static void DrawAim(Camera3D camera, sim::Vec3 feet, bool crouched, float yaw, float pitch) {
    constexpr float marker_distance = 18.0f;
    const float horizontal = marker_distance * std::cos(pitch);
    const float muzzle = crouched ? sim::kCrouchedMuzzleHeight : sim::kStandingMuzzleHeight;
    const auto marker = GetWorldToScreen({feet.x + horizontal * std::sin(yaw),
        feet.y + muzzle + marker_distance * std::sin(pitch), feet.z + horizontal * std::cos(yaw)}, camera);
    DrawCircleLinesV(marker, 6.0f, DARKGRAY);
    DrawCircleV(marker, 1.5f, GOLD);
}

// 从部署画面回到角色时，把朝向拆成水平旋转和俯仰，沿短弧旋转，避免相机从目标中间穿过。
static Camera3D TransitionCamera(Viewer& v, Camera3D camera) {
    auto& motion = v.motion;
    if (v.display.deploy.Active()) {
        motion.deploying = true;
        motion.last_deploy = DeploymentCamera(v, camera);
        return motion.last_deploy;
    }
    if (std::exchange(motion.deploying, false) && !v.hud.match_over)
        motion.dive_left = CameraMotion::dive_time;
    if (motion.dive_left <= 0) return camera;
    const float t = motion.dive_left / CameraMotion::dive_time;
    const float blend = t*t*(3 - 2*t);
    const auto& from = motion.last_deploy;
    const auto a = Vector3Subtract(camera.position, camera.target);
    const auto b = Vector3Subtract(from.position, from.target);
    const float start = std::atan2(a.x, a.z);
    const float angle = start + blend * std::remainder(std::atan2(b.x,b.z) - start, kTurn);
    const float radius = Lerp(std::hypot(a.x,a.z), std::hypot(b.x,b.z), blend);
    camera.target = Vector3Lerp(camera.target, from.target, blend);
    camera.position = Vector3Add(camera.target, {radius*std::sin(angle), Lerp(a.y,b.y,blend), radius*std::cos(angle)});
    camera.fovy = Lerp(camera.fovy, from.fovy, blend);
    motion.dive_left = std::max(0.f, motion.dive_left - GetFrameTime());
    return camera;
}

// 天顶到地平线分成两层渐变。港口用冷色雾带，靶场用浅蓝晴空。
static void DrawSky(bool harbor, const Camera3D& camera) {
    const int w = GetScreenWidth(), h = GetScreenHeight();
    // 视线往下时，地平线会靠近屏幕上沿。把浅色雾带跟着上移，避免它总是藏在地面后方。
    const auto d = Vector3Subtract(camera.target, camera.position);
    const float slope = d.y / std::max(.001f, std::hypot(d.x, d.z));
    const float horizon_y = h * .5f * (1 + slope / std::tan(camera.fovy * DEG2RAD * .5f));
    const int sky = int(std::clamp(horizon_y + h*.045f, 2.f, float(std::max(2,h))));
    const int split = sky/2;
    const Color top = harbor ? Color{83, 114, 143, 255} : Color{82, 167, 228, 255};
    const Color middle = harbor ? Color{161, 186, 198, 255} : Color{173, 221, 248, 255};
    const Color horizon = harbor ? Color{209, 215, 216, 255} : Color{255, 245, 220, 255};
    ClearBackground(horizon);
    DrawRectangleGradientV(0, 0, w, split, top, middle);
    DrawRectangleGradientV(0, split, w, sky - split, middle, horizon);
}

Camera3D DrawWorld(Viewer& v, const MatchFrame& frame, bool ads) {
    const auto& game = *v.game;
    const auto predicted = FromSoA(frame.view.camera_pos);
    const bool deploying = v.display.deploy.Active();
    Camera3D camera = TransitionCamera(v, MakeCamera(v, frame, ads && !deploying));
    const std::string_view theme = game.cooked.theme_id[0] ? game.cooked.theme_id : v.content.CurrentMap().theme_id.c_str();
    const bool harbor = theme == "rotterdam_harbor";
    DrawSky(harbor, camera);
    BeginMode3D(camera);
    DrawCooked(v, frame.view, harbor);
    if (frame.tactical) DrawFlags(v.hud, v.content, game.map_info, v.display);
    const bool aiming = v.motion.ads > 0;
    if (game.sandbox && v.show_authority && !aiming && (!frame.tactical || v.menu.settings.debug)) {
        const auto& authority = game.sandbox->Authority();
        if (authority.health > 0) DrawAuthority(authority.position, authority.crouched, game.config);
    }
    const bool local_crouched = DrawPlayers(v, frame, camera.position, aiming);
    DrawProjectiles(frame.view);
    DrawParticles(v.feedback);
    EndMode3D();

    // 机械瞄具、红点和瞄准镜统一由二维界面按开镜进度画，避免中心准星重叠。
    if (!deploying && !aiming && v.motion.dive_left <= 0)
        DrawAim(camera, predicted, local_crouched, v.orbit.yaw, v.orbit.AimPitch());
    return camera;
}

} // namespace viewer
