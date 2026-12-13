#include "character_locomotion.hpp"

#include <Jolt/Math/Trigonometry.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/ShapeCast.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/StateRecorder.h>

#include <algorithm>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstring>

namespace sim::world_detail {
namespace {

// Jolt 5.2 序列化角色时依次写 CharacterBase、运动状态、接触数和各条接触。
// Vec3 在 StateRecorder 中紧密写入 XYZ，省略 SIMD 填充。
constexpr std::size_t kJoltVecBytes = 3 * sizeof(float);
constexpr std::size_t kContactCountOffset =
    sizeof(JPH::CharacterBase::EGroundState) + sizeof(JPH::BodyID) + sizeof(JPH::SubShapeID) +
    5 * kJoltVecBytes + sizeof(JPH::Quat) + sizeof(float) + sizeof(bool);
constexpr std::size_t kSavedContactBytes =
    4 * kJoltVecBytes + 2 * sizeof(float) + sizeof(JPH::BodyID) + sizeof(JPH::SubShapeID) +
    sizeof(JPH::EMotionType) + 3 * sizeof(bool);

// 把 Jolt 的存取接口接到调用方提供的定长字节区。读写都会推进游标，空间不足时标记失败，Size 返回 0，供热重载流程识别。
class LocalStateRecorder final : public JPH::StateRecorder {
public:
    // 提供可写缓冲区会选择保存模式，Jolt 把角色状态写入调用方的内存。
    explicit LocalStateRecorder(std::span<std::byte> output) : output_(output) {}
    // 提供只读缓冲区会选择恢复模式，Jolt 从已有字节中重建角色状态。
    explicit LocalStateRecorder(std::span<const std::byte> input) : input_(input) {}

    // 将 Jolt 本次给出的片段追加到保存区。剩余容量不够就标记失败并停止本次写入，留给上层通过 Size 判断记录不可用。
    void WriteBytes(const void* data, std::size_t size) override {
        if (size > output_.size() - offset_) {
            failed_ = true;
            return;
        }
        std::memcpy(output_.data() + offset_, data, size);
        offset_ += size;
    }
    // 恢复时要把正好 size 字节交给 Jolt。剩余数据太短就将目标区清零并标记失败，避免把残留内容误读成接触数据。
    void ReadBytes(void* data, std::size_t size) override {
        if (size > input_.size() - offset_) {
            std::memset(data, 0, size);
            failed_ = true;
            return;
        }
        std::memcpy(data, input_.data() + offset_, size);
        offset_ += size;
    }
    // 这里在越界后才报告结束。恰好读完最后一个合法字节仍视为成功。
    bool IsEOF() const override { return failed_; }
    // 越界读写会留下失败标记，供 Jolt 查询本次记录是否还能使用。
    bool IsFailed() const override { return failed_; }
    // 成功时返回已处理的字节数，失败返回零，调用方可据此丢弃不完整的记录。
    std::uint32_t Size() const { return failed_ ? 0 : std::uint32_t(offset_); }

private:
    std::span<std::byte> output_{};
    std::span<const std::byte> input_{};
    std::size_t offset_ = 0;
    bool failed_ = false;
};

// 将 Jolt 内部接地状态枚举转换为对外暴露的纯 C++ 枚举（隔离 Jolt 头文件依赖）
GroundStatus ToGroundStatus(JPH::CharacterVirtual::EGroundState state) {
    switch (state) {
    case JPH::CharacterVirtual::EGroundState::OnGround:
        return GroundStatus::OnGround;      // 稳稳站在可通行坡度内的地面上
    case JPH::CharacterVirtual::EGroundState::OnSteepGround:
        return GroundStatus::OnSteepGround; // 站在超过最大坡度角（如 >45°）的陡坡上，无法站稳
    case JPH::CharacterVirtual::EGroundState::NotSupported:
        return GroundStatus::NotSupported;  // 接触了某物体，但接触点不在脚底支撑体积内（如擦墙）
    case JPH::CharacterVirtual::EGroundState::InAir:
    default:
        return GroundStatus::InAir;         // 完全悬空
    }
}

} // namespace

CharacterLocomotion::CharacterLocomotion(JoltPhysicsHost& host, const WorldConfig& cfg,
                                         const std::uint64_t& tick)
    : physics(host), config(cfg), server_tick(tick) {
    // 两种形状共用于所有槽位，只在建场时创建一次。
    const float r = config.capsule_radius;          // 胶囊体半径（默认 0.35m）
    const float half_h = config.capsule_half_height; // 中间圆柱段半高（默认 0.55m，总高 = 2*0.55 + 2*0.35 = 1.80m）

    // 两种胶囊体都把原点固定在脚底。自定义大半径保持站立配置，
    // 蹲伏半径最多 0.60 m，此时使用等高的球形胶囊端点。
    const auto make_capsule = [](float radius, float half_height) -> JPH::ShapeRefC {
        JPH::ShapeRefC shape;
        if (half_height > 0.0f) {
            shape = new JPH::CapsuleShape(half_height, radius);
        } else {
            shape = new JPH::SphereShape(radius);
        }
        return JPH::RotatedTranslatedShapeSettings(
            JPH::Vec3(0.0f, half_height + radius, 0.0f), JPH::Quat::sIdentity(), shape).Create().Get();
    };
    standing_capsule = make_capsule(r, half_h);
    const float crouch_radius = std::min(r, 0.5f * kCrouchedCapsuleHeight);
    crouched_capsule = make_capsule(crouch_radius, 0.5f * kCrouchedCapsuleHeight - crouch_radius);

    JPH::Ref<JPH::CharacterVirtualSettings> char_settings = new JPH::CharacterVirtualSettings();
    char_settings->mMaxSlopeAngle = JPH::DegreesToRadians(45.0f); // 最大可站立/行走坡度：45 度
    char_settings->mMaxStrength = 100.0f;                         // 角色推开动态刚体的最大推力（牛顿）
    char_settings->mShape = standing_capsule;                     // 绑定平移后的站立胶囊体形状
    char_settings->mBackFaceMode = JPH::EBackFaceMode::CollideWithBackFaces;
    char_settings->mCharacterPadding = 0.02f;                     // 胶囊体外围 2cm 缓冲皮肤，避免浮点误差导致贴死穿模
    char_settings->mPenetrationRecoverySpeed = 1.0f;              // 若发生轻微穿透，单帧内 100% 推出恢复
    char_settings->mPredictiveContactDistance = 0.1f;             // 提前探测外围 10cm 接触面，使斜坡与墙面滑动更平顺

    // 支撑面判定平面：法线朝 +Y，偏移 -r（对应平移后脚底上方的下半球球心高度 y = r 处）。
    // 含义是“只有接触点位于胶囊体下半球面时才算踩住支撑物”，防止角色擦墙走时把竖直墙面误判为地面。
    char_settings->mSupportingVolume = JPH::Plane(JPH::Vec3::sAxisY(), -r);

    const JPH::RVec3 spawn(config.spawn_pos.x, config.spawn_pos.y, config.spawn_pos.z);
    for (auto& slot : slots) {
        slot.character = new JPH::CharacterVirtual(char_settings, spawn,
            JPH::Quat::sIdentity(), 0, &physics.System());
        slot.character->SetCharacterVsCharacterCollision(&physics.Characters());
        // 预留命中上限与 MoveToContact 的一个额外接触。
        auto& contacts = const_cast<JPH::CharacterVirtual::ContactList&>(slot.character->GetActiveContacts());
        contacts.reserve(slot.character->GetMaxNumHits() + 1);
        slot.state.position = config.spawn_pos;
        slot.spawn_position = config.spawn_pos;
    }
    slots[0].state.active = true;
    physics.Characters().SetSlot(0, slots[0].character.GetPtr());
}

// 改变蹲姿也要更换物理形状。特别是尝试站起时，如果新胶囊会穿入天花板或其他角色，就维持蹲伏，状态与碰撞体保持一致。
void CharacterLocomotion::UpdateStance(CharacterSlot& slot, bool wants_crouch) {
    if (slot.state.crouched == wants_crouch) {
        return;
    }
    auto& character = *slot.character;
    const auto broad = physics.System().GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
    const auto layer = physics.System().GetDefaultLayerFilter(Layers::MOVING);
    character.SetShape(wants_crouch ? crouched_capsule : standing_capsule, FLT_MAX,
                       broad, layer, {}, {}, physics.Scratch());
    if (!wants_crouch) {
        // Jolt 5.2 的角色间回调读取 GetShape()。用候选形状查询地形和其他角色，
        // 在任何移动发生前撤销被阻挡的起立，脚底原点始终保持不动。
        JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hits;
        const auto position = character.GetPosition();
        character.CheckCollision(position, character.GetRotation(), JPH::Vec3::sZero(),
                                 0.0f, standing_capsule, position, hits, broad, layer, {}, {});
        if (hits.HadHit() && hits.mHit.mPenetrationDepth > 0.001f) {
            character.SetShape(crouched_capsule, FLT_MAX, broad, layer, {}, {}, physics.Scratch());
            return;
        }
    }
    slot.state.crouched = wants_crouch;
    character.RefreshContacts(broad, layer, {}, {}, physics.Scratch());
}

// 普通移动、疾跑和滑铲共用下方的一次碰撞步进。翻越沿预先检查的路线移动，
// AdvanceVault 成功就直接返回，避免同一帧再走一次。中途被挡则继续普通移动。
void CharacterLocomotion::StepSlot(CharacterSlot& slot, const SimInputCmd& input, std::uint64_t tick) {
    constexpr float dt = SimWorld::kFixedDeltaTime;
    auto* ch = slot.character.GetPtr();
    auto& t = slot.state.tactical;
    bool sprint = false;
    bool sliding = false;
    const bool crouch = (input.button_mask & SIM_BTN_CROUCH) != 0;
    if (config.tactical_gameplay) {
        // 找出当前按下而上一帧没按的键。这样长按蹲键不会被连续识别为多次点击。
        const auto edges = std::uint16_t(input.button_mask & ~t.previous_buttons);
        const bool was_sprinting = t.stance == SIM_STANCE_SPRINT || t.stance == SIM_STANCE_CROUCH_SPRINT;
        sprint = (input.button_mask & SIM_BTN_SPRINT) && input.move_forward_q7 > 0;
        if (t.slide_cooldown) --t.slide_cooldown;
        if (t.crouch_tap_ticks) --t.crouch_tap_ticks;
        const bool double_tap = (edges & SIM_BTN_CROUCH) && t.crouch_tap_ticks;
        if (edges & SIM_BTN_CROUCH) t.crouch_tap_ticks = 15;
        const float yaw = input.yaw_q16 * kQ16Radians;
        const JPH::Vec3 forward(JPH::Sin(yaw), 0, JPH::Cos(yaw));
        if (t.slide_ticks == 0 && t.slide_cooldown == 0 && was_sprinting &&
            slot.state.is_supported && ((edges & SIM_BTN_SLIDE) || double_tap)) {
            const auto& v = slot.state.linear_velocity;
            const JPH::Vec3 dir(v.x, 0, v.z);
            if (dir.LengthSq() >= config.move_speed * config.move_speed * 0.64f) {
                WriteXYZ(t.slide_dir, ToSimVec(dir.Normalized()));
                t.slide_ticks = 24;
            }
        }
        if (!t.vault_ticks && !t.slide_ticks && (edges & SIM_BTN_JUMP) &&
            input.move_forward_q7 > 0 && slot.state.is_supported) BeginVault(slot, forward);
        // 等装备也检查过按键的上升沿，再由 TacticalWeapon 统一记下本步按键。
        if (t.vault_ticks && AdvanceVault(slot, input, tick)) return;
        sliding = t.slide_ticks != 0;
        UpdateStance(slot, crouch || sliding);
        t.stance = sliding ? SIM_STANCE_SLIDE : sprint
            ? (slot.state.crouched ? SIM_STANCE_CROUCH_SPRINT : SIM_STANCE_SPRINT)
            : (slot.state.crouched ? SIM_STANCE_CROUCH : SIM_STANCE_STAND);
    } else {
        UpdateStance(slot, crouch);
    }

    // 1. 采样支撑面速度和上一帧竖直速度。
    ch->UpdateGroundVelocity();

    const JPH::Vec3 gravity = physics.System().GetGravity();
    const JPH::Vec3 up = ch->GetUp();
    const JPH::Vec3 current_vel = ch->GetLinearVelocity();

    // 通过点积仅保留上一帧的竖直速度分量（如下落速度），丢弃旧帧水平速度，实现“松手即停”的干脆控制感
    const JPH::Vec3 current_vertical_vel = current_vel.Dot(up) * up;

    // 2. 反解量化输入。先在角色局部坐标限制斜向幅度，再用同一套 Jolt 三角函数旋转到世界坐标。
    constexpr float kQ7Scale = 1.0f / 127.0f;
    JPH::Vec3 local_move(std::max(-127, int(input.move_right_q7)) * kQ7Scale,
                         0.0f, std::max(-127, int(input.move_forward_q7)) * kQ7Scale);
    if (local_move.LengthSq() > 1.0f) {
        local_move = local_move.Normalized();
    }
    const float yaw = input.yaw_q16 * kQ16Radians;
    const float sin_yaw = JPH::Sin(yaw);
    const float cos_yaw = JPH::Cos(yaw);
    const JPH::Vec3 move_dir(local_move.GetZ() * sin_yaw + local_move.GetX() * cos_yaw,
                            0.0f, local_move.GetZ() * cos_yaw - local_move.GetX() * sin_yaw);
    JPH::Vec3 desired_horizontal_vel = move_dir * (config.move_speed *
        (sprint ? (slot.state.crouched ? 0.95f : 1.35f) : (slot.state.crouched ? 0.6f : 1.0f)));
    // 疾行只增加两种冲刺的水平速度，滑铲有自己独立的速度曲线。
    if (sprint && !sliding && slot.loadout.Has(SprintBoost)) desired_horizontal_vel *= 1.10f;
    if (sliding) {
        const float speed = 0.6f + 0.85f * float(t.slide_ticks - 1) / 23.0f;
        desired_horizontal_vel = JPH::Vec3(t.slide_dir[0], 0, t.slide_dir[2]) * (config.move_speed * speed);
        if (--t.slide_ticks == 0) t.slide_cooldown = 45;
    }

    // 3. 根据当前接地状态合成最终线速度。
    JPH::Vec3 new_velocity;
    if (ch->GetGroundState() == JPH::CharacterVirtual::EGroundState::OnGround) {
        // 踩稳地面：继承地面速度 + 本帧水平移动速度（清零下落残留速度）
        new_velocity = ch->GetGroundVelocity() + desired_horizontal_vel;
        if ((input.button_mask & SIM_BUTTON_JUMP) && !sliding) {
            new_velocity += up * config.jump_speed;
        }
    } else {
        // 悬空或陡坡滑落：在原有竖直速度基础上积分一帧重力加速度 (v_y += g * dt)，叠加水平空中控制速度
        new_velocity = current_vertical_vel + gravity * dt + desired_horizontal_vel;
    }

    ch->SetLinearVelocity(new_velocity);

    // 4. ExtendedUpdate 扫掠胶囊体并解算接触。满足条件时还会尝试贴地
    //    （StickToFloor）或跨台阶（WalkStairs）。
    JPH::CharacterVirtual::ExtendedUpdateSettings update_settings;
    ch->ExtendedUpdate(
        dt,
        gravity,
        update_settings,
        physics.System().GetDefaultBroadPhaseLayerFilter(Layers::MOVING),
        physics.System().GetDefaultLayerFilter(Layers::MOVING),
        {}, // BodyFilter：默认空过滤器（不忽略特定刚体）
        {}, // ShapeFilter：默认空过滤器（不忽略特定子形状）
        physics.Scratch()
    );

    slot.state.tick = tick;
    slot.state.yaw_q16 = input.yaw_q16;
    slot.state.pitch_q16 = input.pitch_q16;
    StorePose(slot);
}

// ============================================================================
// 战术动作的逐步推进
// ============================================================================
// 使用当前物理场景检查翻越路线。刚体编号用来核对墙面和顶面是否属于同一个障碍。
bool CharacterLocomotion::FindVaultLanding(const CharacterSlot& slot, JPH::Vec3Arg dir, Vec3& landing_pos) const {
    const auto& query = physics.System().GetNarrowPhaseQuery();
    const auto broad = JPH::SpecifiedBroadPhaseLayerFilter(BroadPhaseLayers::NON_MOVING);
    const auto layer = JPH::SpecifiedObjectLayerFilter(Layers::NON_MOVING);
    const auto cast = [&](JPH::Vec3Arg origin, JPH::Vec3Arg delta) -> VaultHit {
        JPH::RayCastResult hit;
        if (!query.CastRay({origin, delta}, hit, broad, layer)) return {};
        return {hit.mBodyID.GetIndex(), hit.mFraction};
    };
    const auto blocked = [&](JPH::Vec3Arg p) {
        JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hits;
        slot.character->CheckCollision(p, slot.character->GetRotation(), JPH::Vec3::sZero(),
            0, crouched_capsule, p, hits, broad, layer, {}, {});
        return hits.HadHit() && hits.mHit.mPenetrationDepth > 0.001f;
    };
    return VaultRoute(slot.character->GetPosition(), dir, config.capsule_radius, cast, blocked, landing_pos);
}

// 真正按下跳跃时再检查一次，避免预判后场景发生了变化。
bool CharacterLocomotion::BeginVault(CharacterSlot& slot, JPH::Vec3Arg dir) {
    Vec3 landing{};
    if (!FindVaultLanding(slot, dir, landing)) return false;
    auto& t = slot.state.tactical;
    WriteXYZ(t.vault_start, slot.state.position);
    WriteXYZ(t.vault_end, landing);
    t.vault_ticks = 18;
    return true;
}

bool CharacterLocomotion::AdvanceVault(CharacterSlot& slot, const SimInputCmd& input, std::uint64_t tick) {
    auto& t = slot.state.tactical;
    auto& ch = *slot.character;
    UpdateStance(slot, true);
    // 18 个固定步里，先在前 8 步升高，再用 10 步向前。每步检查即将到达的位置，途中出现阻挡即可中断。
    const float step = float(19 - t.vault_ticks);
    const float y = std::min(step / 8.0f, 1.0f);
    const float xz = std::max(step - 8.0f, 0.0f) / 10.0f;
    const auto smooth = [](float x) { return x*x*(3.0f - 2.0f*x); };
    const JPH::RVec3 target(
        std::lerp(t.vault_start[0], t.vault_end[0], smooth(xz)),
        std::lerp(t.vault_start[1], t.vault_end[1], smooth(y)),
        std::lerp(t.vault_start[2], t.vault_end[2], smooth(xz)));
    const auto broad = physics.System().GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
    const auto layer = physics.System().GetDefaultLayerFilter(Layers::MOVING);
    JPH::ClosestHitCollisionCollector<JPH::CollideShapeCollector> hits;
    ch.CheckCollision(target, ch.GetRotation(), JPH::Vec3::sZero(), 0,
                      crouched_capsule, target, hits, broad, layer, {}, {});
    if (hits.HadHit() && hits.mHit.mPenetrationDepth > 0.001f) {
        t.vault_ticks = 0;
        return false;
    }
    const auto delta = target - ch.GetPosition();
    ch.SetPosition(target);
    ch.SetLinearVelocity(JPH::Vec3(delta) / SimWorld::kFixedDeltaTime);
    if (--t.vault_ticks == 0) ch.SetLinearVelocity(JPH::Vec3::sZero());
    ch.RefreshContacts(broad, layer, {}, {}, physics.Scratch());
    slot.state.tick = tick;
    slot.state.yaw_q16 = input.yaw_q16;
    slot.state.pitch_q16 = input.pitch_q16;
    t.stance = SIM_STANCE_VAULT;
    StorePose(slot);
    return true;
}

// 把 Jolt 本步解出的脚底坐标、速度和接触状态拷到公共数据结构；网络快照和预测器都从这份结果读。
void CharacterLocomotion::StorePose(CharacterSlot& slot) {
    const auto& character = *slot.character;
    // slot 一定来自固定槽表，用它在表中的位置同步碰撞查询所需的三个数。
    physics.Characters().UpdateBounds(static_cast<std::size_t>(&slot - slots.data()), character);
    const auto pos = character.GetPosition();
    const auto vel = character.GetLinearVelocity();
    slot.state.position = {float(pos.GetX()), float(pos.GetY()), float(pos.GetZ())};
    slot.state.linear_velocity = {vel.GetX(), vel.GetY(), vel.GetZ()};
    slot.state.ground_status = ToGroundStatus(character.GetGroundState());
    slot.state.is_supported = character.IsSupported();
}

// 先写游戏状态、登记这名角色能否发生碰撞。存活角色还需恢复 Jolt 的形状与接触，倒地或未激活角色从碰撞表移除后即可返回。
void CharacterLocomotion::SetSlotState(std::size_t slot_id, const CharacterState& state,
                                        const WeaponCatalog& weapons) {
    auto& slot = slots[slot_id];
    auto& character = *slot.character;
    // 新状态不继承旧生命的等待标记。
    slot.waiting_for_deploy = false;
    const bool collidable = state.active && state.health > 0;
    // 只有新生命才清空背包。普通的满血对账仍可能发生在切枪之后，不能借此补满其他弹匣。
    if (!collidable || !slot.state.active || !slot.state.health || (!server_tick && !state.tick)) {
        slot.magazines = {};
        slot.last_damage_tick = server_tick;
    } else if (config.tactical_gameplay && state.tick < slot.state.tick) {
        const auto& frame = magazine_history[state.tick % kPredictionRingSize];
        if (frame.owner == slot_id && frame.tick == state.tick) slot.magazines = frame.magazines;
    }
    if (state.health < slot.state.health) slot.last_damage_tick = server_tick;
    if (collidable && (!slot.state.active || slot.state.health == 0)) {
        slot.life_start_tick = server_tick;
        slot.primary_cooldown = 0;
        slot.explosive_cooldown = 0;
    }
    const auto old_weapon = slot.state.tactical.weapon;
    slot.state = state;
    if (config.tactical_gameplay && state.tick == 0 && state.active && state.tactical.ammo == 0) {
        const auto& preset = weapons.At(old_weapon);
        slot.state.tactical.weapon = preset.id;
        slot.state.tactical.ammo = preset.ammo;
    }
    physics.Characters().SetSlot(slot_id, collidable ? &character : nullptr);
    if (!collidable) {
        return;
    }
    const auto broad = physics.System().GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
    const auto layer = physics.System().GetDefaultLayerFilter(Layers::MOVING);
    character.SetPosition(JPH::RVec3(state.position.x, state.position.y, state.position.z));
    character.SetLinearVelocity(JPH::Vec3(state.linear_velocity.x, state.linear_velocity.y,
                                         state.linear_velocity.z));
    // 权威姿态与坐标一起恢复；下一帧从恢复后的形状与支撑状态继续预测。
    character.SetShape(state.crouched ? crouched_capsule : standing_capsule, FLT_MAX,
                       broad, layer, {}, {}, physics.Scratch());
    character.RefreshContacts(broad, layer, {}, {}, physics.Scratch());
    StorePose(slot);
}

// 重部署要停止移动。清空旧接触时保留已经申请的空间，复活时可以继续使用。
void CharacterLocomotion::StopForRedeploy(std::size_t slot_id) {
    auto& character = *slots[slot_id].character;
    character.SetLinearVelocity(JPH::Vec3::sZero());
    const_cast<JPH::CharacterVirtual::ContactList&>(character.GetActiveContacts()).clear();
}

// 世界碰撞几何改变后，逐个刷新仍存活角色脚下和周围的接触，并回写状态，避免下个输入仍沿用已消失的平台。
void CharacterLocomotion::RefreshLiveContacts() {
    const auto broad = physics.System().GetDefaultBroadPhaseLayerFilter(Layers::MOVING);
    const auto layer = physics.System().GetDefaultLayerFilter(Layers::MOVING);
    for (auto& slot : slots) {
        if (slot.state.active && slot.state.health > 0) {
            slot.character->RefreshContacts(broad, layer, {}, {}, physics.Scratch());
            StorePose(slot);
        }
    }
}

void CharacterLocomotion::SavePredictedMagazines(std::size_t slot_id, std::uint64_t tick) {
    magazine_history[tick % kPredictionRingSize] = {slots[slot_id].magazines, tick, slot_id};
}

// 让指定槽位的 Jolt 角色把内部接触与运动数据写入 state.data，再记录有效长度。这样热重载只需恢复写入过的部分。
void CharacterLocomotion::SaveLocalPhysics(std::size_t slot_id, LocalPhysicsState& state) const {
    LocalStateRecorder recorder{std::span<std::byte>(state.data)};
    slots[slot_id].character->SaveState(recorder);
    // 热重载还会恢复旧输入。把弹匣和对应的预测历史接在物理记录后面，复用原来的定长空间。
    if (config.tactical_gameplay) {
        const auto& magazines = slots[slot_id].magazines;
        recorder.WriteBytes(&magazines, sizeof(magazines));
        recorder.WriteBytes(&magazine_history, sizeof(magazine_history));
    }
    state.size = recorder.Size();
}

// 先核对最小头长和总容量，再从规定偏移读出接触数。总长必须正好容得下这些记录，才允许让 Jolt 从头恢复。
bool CharacterLocomotion::IsValidLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) const {
    constexpr auto prefix = kContactCountOffset + sizeof(JPH::uint32);
    if (slot_id >= kMaxPlayers || state.size < prefix || state.size > state.data.size()) {
        return false;
    }
    JPH::uint32 contacts = 0;
    std::memcpy(&contacts, state.data.data() + kContactCountOffset, sizeof(contacts));
    if (contacts > slots[slot_id].character->GetMaxNumHits() + 1) return false;
    // 兼容只有物理记录的旧存档。若带有弹匣，则整组数据都必须在场。
    const auto physics_bytes = prefix + contacts * kSavedContactBytes;
    return state.size == physics_bytes ||
           state.size == physics_bytes + sizeof(Magazines) + sizeof(magazine_history);
}

// 这里假定调用者已验证输入记录。只将保存时的有效前缀借给读取器，并按当初保存的布局交还给同一槽位的 Jolt 角色。
void CharacterLocomotion::RestoreLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) {
    assert(IsValidLocalPhysics(slot_id, state));
    LocalStateRecorder recorder{std::span<const std::byte>(state.data).first(state.size)};
    auto& slot = slots[slot_id];
    slot.character->RestoreState(recorder);
    physics.Characters().UpdateBounds(slot_id, *slot.character);
    if (recorder.Size() < state.size) {
        recorder.ReadBytes(&slot.magazines, sizeof(slot.magazines));
        recorder.ReadBytes(&magazine_history, sizeof(magazine_history));
    }
    assert(recorder.Size() == state.size);
}

} // namespace sim::world_detail
