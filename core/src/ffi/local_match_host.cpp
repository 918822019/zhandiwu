#include "local_match_host.hpp"
#include "coord_export.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace sim::ffi {
namespace {

// 单机对局和界面提示共用小队编号。每 8 个槽分成两个小队，例如 0、2、4、6 属于小队 0。
constexpr std::uint8_t SquadForSlot(std::uint8_t slot) {
    return std::uint8_t((slot / 8) * 2 + slot % 2);
}

constexpr std::size_t kLocalSlots = 16;
using LocalSpawns = std::array<sim::Vec3, kLocalSlots>;

// 0 号是本机玩家。单机的裁决和预测共用这份设置，给他配破片手雷（2），不附加被动技能（0）。
bool ConfigureLocalPlayer(SimWorld& world) {
    return world.ConfigureSlotLoadout(0, 2, 0);
}

// 每队八个槽共用一张固定表。两边各配一名破墙手，0 号玩家始终从突击步枪开始。
// 目录只有旧版四件装备时，用突击步枪填补轻机枪的位置；较小的自定义目录沿用默认装备。
bool ConfigureLocalSquads(sim::SimWorld& match) {
    const auto count = match.WeaponCount();
    std::uint8_t support = SIM_WEAPON_ASSAULT;
    // 只有前四项编号固定。额外装备按目录名查找，防止第 5 项换成别的装备时选错。
    for (std::size_t i = 4; i < count; ++i) {
        if (std::strcmp(match.WeaponAt(i).slug, "lmg_support") == 0) {
            support = std::uint8_t(i);
            break;
        }
    }
    const std::uint8_t loadout[] = {
        SIM_WEAPON_ASSAULT, SIM_WEAPON_SMG, SIM_WEAPON_SNIPER, SIM_WEAPON_ROCKET,
        SIM_WEAPON_ASSAULT, support, SIM_WEAPON_SMG, SIM_WEAPON_ASSAULT
    };
    static_assert(std::size(loadout) * 2 == kLocalSlots);
    for (std::uint8_t i = 0; i < kLocalSlots; ++i) {
        const auto weapon = count >= 4 ? loadout[i / 2] : std::uint8_t(SIM_WEAPON_ASSAULT);
        if (!match.ConfigureSlot(i, i % 2, SquadForSlot(i), i != 0, weapon)) return false;
    }
    return ConfigureLocalPlayer(match);
}

// 偶数槽属于 0 队，奇数槽属于 1 队。按队伍分别取点，地图里两队的记录就算没有交替排列也能用。
bool ReadLocalSpawns(const sim::SimWorld& world, LocalSpawns& spawns) {
    for (std::size_t team = 0; team < 2; ++team) {
        std::size_t slot = team;
        for (const auto& point : world.MapLocalSpawns()) {
            if (slot >= spawns.size()) break;
            if (point.team != team) continue;
            spawns[slot] = point.position;
            slot += 2;
        }
        // 精确点不够时，把出生区的长边分成四格，短边分成两格，依次使用每格的中心。
        // 顺序只取决于地图文件，不用随机数，所以重开时每个人仍在原地出生。
        for (const auto& zone : world.MapSpawnZones()) {
            if (slot >= spawns.size()) break;
            if (zone.team != team) continue;
            const bool wide = zone.half_extent.x >= zone.half_extent.z;
            const int cols = wide ? 4 : 2;
            const int rows = wide ? 2 : 4;
            const float dx = 2.0f * zone.half_extent.x / float(cols);
            const float dz = 2.0f * zone.half_extent.z / float(rows);
            // 检查范围不超过半格，防止一个精确点占去两格。
            const float clearance = std::min({0.75f, dx * 0.5f, dz * 0.5f});
            for (int cell = 0; cell < 8 && slot < spawns.size(); ++cell) {
                const sim::Vec3 candidate{
                    zone.center.x + (float(cell % cols) - 0.5f * (cols - 1)) * dx,
                    zone.center.y + std::min(0.1f, zone.half_extent.y),
                    zone.center.z + (float(cell / cols) - 0.5f * (rows - 1)) * dz
                };
                // 跳过已被队友占用的格子，尽量让两个半径 0.35 米的角色之间留出少许空隙。
                bool taken = false;
                for (std::size_t i = team; i < slot; i += 2) {
                    const float x = spawns[i].x - candidate.x, z = spawns[i].z - candidate.z;
                    if (x * x + z * z < clearance * clearance) { taken = true; break; }
                }
                if (taken || !IsFinite(candidate)) continue;
                spawns[slot] = candidate;
                slot += 2;
            }
        }
        // 新图没有给本队留够位置，开局失败，避免误用另一张地图的坐标。
        if (slot < spawns.size()) return false;
    }
    return true;
}

// 单机也要有一个负责裁决的世界。先装入动作和装备，再把真人放到槽 0，其余槽交给机器人。
std::unique_ptr<sim::SimWorld> CreateLocalMatch(std::span<const std::byte> map,
                                                std::span<const std::byte> animation,
                                                const sim::WeaponCatalog& weapons) {
    auto match = std::make_unique<sim::SimWorld>(sim::WorldConfig{.tactical_gameplay = true}, map);
    if (!match->LoadAnimationPack(animation) || !match->SetWeaponCatalog(weapons)) return nullptr;
    LocalSpawns spawns{};
    if (match->GetMapVersion() == 1) {
        // 旧地图文件里没有旗点和出生点，沿用原来的鹿特丹布局。
        constexpr sim::Vec3 flags[] = {{-11.5f, 0, -10.5f}, {0, 0, 0}, {14.5f, 0, 12}};
        if (!match->ConfigureFlags(flags)) return nullptr;
        spawns = {{
            {-16, .1f, -26}, {12, .1f, 18}, {-13, .1f, -23}, {15, .1f, 18},
            {-15, .1f, -21}, {12, .1f, 21}, {-18, .1f, -20}, { 9, .1f, 17},
            { -8, .1f, -12}, { 8, .1f, 10}, { -6, .1f, -12}, { 6, .1f, 11},
            { -8, .1f, -15}, { 8, .1f, 13}, { -5, .1f, -15}, { 6, .1f, 14}
        }};
    } else {
        // 新图的旗点和各自的半径已经由 SimWorld 初始化，这里只需要分配出生点。
        if (!ReadLocalSpawns(*match, spawns)) return nullptr;
    }
    if (!ConfigureLocalSquads(*match)) return nullptr;
    for (uint8_t i = 0; i < spawns.size(); ++i) {
        // 单机开局先让电脑队员就位、举枪半秒，避免出生点相互可见时刚落地就减员。
        // 真人仍能立刻操作，开局后补载目录也只更新装备与弹药。
        sim::CharacterState spawn{.position = spawns[i]};
        if (i != 0) spawn.tactical.raise_ticks = 30;
        match->SetCharacterState(i, spawn);
    }
    return match;
}

} // namespace

// 比较距离的平方就能找出最近的队友。两人同样近时选较小槽号，结果就不会受列表顺序影响。
std::uint8_t NearestSquadmate(const SimWorldSnapshot& snapshot, std::uint8_t local_slot, sim::Vec3 position) {
    std::uint8_t next = UINT8_MAX;
    float nearest = std::numeric_limits<float>::infinity();
    for (std::uint32_t i = 0; i < snapshot.player_count; ++i) {
        const auto& player = snapshot.players[i];
        const auto slot = player.slot_id;
        if (!player.active || !player.health || slot == local_slot ||
            SquadForSlot(slot) != SquadForSlot(local_slot)) continue;
        const float dx = player.pos[0] - position.x;
        const float dy = player.pos[1] - position.y;
        const float dz = player.pos[2] - position.z;
        const float distance = dx * dx + dy * dy + dz * dz;
        if (distance < nearest || (distance == nearest && slot < next)) {
            next = slot;
            nearest = distance;
        }
    }
    return next;
}

// 第一帧开始前可以补装目录。两个世界要同时使用同一份装备数据，才能正确对账。
bool LocalMatchHost::SetWeapons(const WeaponCatalog& catalog, SimWorld& prediction) {
    if (match_ && (!match_->SetWeaponCatalog(catalog) || !ConfigureLocalSquads(*match_))) return false;
    if (!prediction.SetWeaponCatalog(catalog)) return false;
    weapons_ = catalog;
    return true;
}

std::unique_ptr<SimWorld> LocalMatchHost::Prepare(std::span<const std::byte> map,
                                                  std::span<const std::byte> animation,
                                                  SimWorld& prediction) {
    std::vector<std::byte> saved_map(map.begin(), map.end());
    std::vector<std::byte> saved_animation(animation.begin(), animation.end());
    auto match = CreateLocalMatch(saved_map, saved_animation, weapons_);
    // 预测和裁决的世界必须使用同一张地图，否则角色可能只在其中一边撞墙。
    if (!match || match->GetMapCRC64() != prediction.GetMapCRC64() ||
        !prediction.LoadAnimationPack(saved_animation)) return nullptr;
    // 快照里不带道具编号。让预测端也先认出 G 键是用道具，避免手持火箭筒时误扣弹药。
    prediction.EnableTacticalGameplay();
    if (!ConfigureLocalPlayer(prediction)) return nullptr;
    map_ = std::move(saved_map);
    animation_ = std::move(saved_animation);
    return match;
}

std::unique_ptr<SimWorld> LocalMatchHost::PrepareRestart() const {
    return CreateLocalMatch(map_, animation_, weapons_);
}

void LocalMatchHost::Adopt(std::unique_ptr<SimWorld> match) {
    match_ = std::move(match);
}

void LocalMatchHost::Step(const SimInputCmd& command, SimTacticalSnapshot& snapshot) {
    // 0 号是输入的主人。即使切换了队员，仍由服务端决定实际操控哪个角色。
    SimWorld::PlayerInputs inputs{};
    inputs[0] = command;
    match_->StepServer(inputs);
    match_->WriteTacticalSnapshot(snapshot, std::uint32_t(command.client_tick), 0);
}

} // namespace sim::ffi
