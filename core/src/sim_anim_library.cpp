#include "sim/sim_anim_library.hpp"
#include "bf_format/crc64.hpp"

#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>

namespace sim {
namespace {

// 把连续帧号折叠为往返的三角波，前半个周期由 -1 升到 1，后半个周期再降回去，用来生成循环动作中的手脚摆动。
constexpr float Stride(std::uint16_t frame, int cycle) {
    const int phase = frame % cycle;
    const int half = cycle / 2;
    const int ramp = phase < half ? phase : cycle - phase;
    return 2.0f * float(ramp) / float(half) - 1.0f;
}

// 内置姿态让没有外部动画包的测试也能运行。每个动作帧用十根局部空间胶囊近似头、躯干和四肢。
AnimPose DefaultPose(AnimId action, std::uint16_t frame) {
    const bool crouched = action == AnimId::Crouch || action == AnimId::CrouchWalk || action == AnimId::Slide;
    const bool airborne = action == AnimId::Air || action == AnimId::Vault;
    const float stride = action == AnimId::Run ? 0.16f * Stride(frame, 24) :
                         action == AnimId::CrouchWalk ? 0.10f * Stride(frame, 36) : 0.0f;
    const float hip = crouched ? 0.55f : 0.91f;
    const float shoulders = crouched ? 0.91f : 1.40f;
    const float head = crouched ? 1.06f : 1.61f;
    const float lean = crouched ? 0.14f : stride * stride;
    AnimPose pose{};
    pose[0] = {{0, head, lean}, {0, head + 0.12f, lean}, 0.125f};
    pose[1] = {{0, hip, 0}, {0, shoulders, lean}, 0.185f};
    for (std::size_t side = 0; side < 2; ++side) {
        const float sign = side == 0 ? -1.0f : 1.0f;
        const float swing = stride * sign;
        const Vec3 shoulder{0.22f * sign, shoulders, lean};
        const Vec3 elbow{0.29f * sign, shoulders - (airborne ? 0.13f : 0.25f), lean - swing};
        const Vec3 hand{0.30f * sign, elbow.y - 0.18f, lean - swing + 0.09f};
        const Vec3 thigh_top{0.115f * sign, hip, 0};
        const Vec3 knee{0.13f * sign, crouched ? 0.30f : airborne ? 0.56f : 0.49f,
                        (crouched ? 0.22f : airborne ? 0.18f : 0.02f) + swing};
        const Vec3 ankle{0.135f * sign, airborne ? 0.25f : 0.09f,
                         airborne ? -0.15f : swing};
        pose[2 + side] = {shoulder, elbow, 0.076f};
        pose[4 + side] = {elbow, hand, 0.065f};
        pose[6 + side] = {thigh_top, knee, 0.098f};
        pose[8 + side] = {knee, ankle, 0.078f};
    }
    return pose;
}

// 从一个动作帧逐字段读出两端点和半径，同时推进 offset。读取前已由 Load 的记录长度检查保证有足够字节。
BoneCapsule DecodeBone(std::span<const std::byte> bytes, std::size_t& offset) {
    auto read_float = [&] {
        const auto bits = std::uint32_t(bf_format::ReadLittle(bytes, offset, 4));
        offset += 4;
        return std::bit_cast<float>(bits);
    };
    return {{read_float(), read_float(), read_float()},
            {read_float(), read_float(), read_float()}, read_float()};
}

// 先给胶囊半径留出余量，再检查端点高度和到竖轴的距离。这样整根胶囊都不会伸出服务器第一轮碰撞筛选使用的外包圆柱。
bool InCylinder(Vec3 point, float radius, float height) {
    return std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.z) &&
           point.y >= radius && point.y <= height - radius &&
           point.x * point.x + point.z * point.z <= (0.65f - radius) * (0.65f - radius);
}

} // namespace

// 构造时填好默认动作表。即使没有提供外部动画，角色历史里引用的每个动作编号也能取到姿势。
SimAnimLibrary::SimAnimLibrary() : counts_{1, 24, 1, 36, 1, 24, 18} {
    for (std::size_t action = 0; action < kActions; ++action) {
        for (std::uint16_t frame = 0; frame < counts_[action]; ++frame) {
            poses_[action][frame] = DefaultPose(static_cast<AnimId>(action), frame);
        }
    }
}

bool SimAnimLibrary::Load(std::span<const std::byte> bytes) {
    constexpr std::size_t frame_size = kBonesPerPose * 7 * 4;
    constexpr std::size_t max_size = bf_format::kAssetHeaderSize + kActions * (2 + frame_size * kMaxFramesPerAction);
    bf_format::AssetHeader header;
    std::span<const std::byte> payload;
    // 文件头由三个格式共用，动作包另要求版本为 1、每秒采样 60 次。
    if (bytes.size() > max_size || !bf_format::ParseAndVerifyHeader(bytes, "SANM", header, payload) ||
        header.version != 1 || header.field != 60) {
        return false;
    }
    // 下面的位置都从正文的第一个字节开始算。
    std::array<std::uint16_t, kActions> counts{};
    std::array<std::size_t, kActions> starts{};
    std::size_t offset = 0, actions = 0;
    while (offset<payload.size() && actions<kActions) {
        if (payload.size()-offset<2) return false;
        // 先读帧数，再用固定的单帧字节数确认整段仍在文件内，记下起始偏移。整个动作目录验证完毕之前不修改当前动作库。
        const auto count=std::uint16_t(bf_format::ReadLittle(payload,offset,2));
        offset+=2;
        if (!count || count>kMaxFramesPerAction || payload.size()-offset<count*frame_size) return false;
        counts[actions]=count;
        starts[actions++]=offset;
        offset+=count*frame_size;
    }
    if (offset!=payload.size() || (actions!=5 && actions!=7)) return false;
    // 五动作文件的第 5 项是 Air；七动作文件最后三项是 Slide、Vault、Air。显式转换后，已发布的 Air 编号仍为 4。
    const auto id=[&](size_t action) {
        if(actions==7 && action>=4) return action==4?size_t(AnimId::Slide):action==5?size_t(AnimId::Vault):size_t(AnimId::Air);
        return action;
    };
    for(size_t action=0;action<actions;++action) {
        offset=starts[action];
        const auto a=static_cast<AnimId>(id(action));
        const float height=(a==AnimId::Crouch||a==AnimId::CrouchWalk||a==AnimId::Slide)?1.35f:1.95f;
        for(size_t bone=0;bone<counts[action]*kBonesPerPose;++bone) {
            const auto capsule=DecodeBone(payload,offset);
            if (!(capsule.radius>0.0f && capsule.radius<=0.65f) ||
                !InCylinder(capsule.a,capsule.radius,height)||!InCylinder(capsule.b,capsule.radius,height)) return false;
        }
    }
    // 逐根检查胶囊的半径和端点，保证都在粗筛用的外包圆柱内；到这里全部验证通过，才会替换库中对应的动作。
    // 写入时再按文件中的动作编号映射至运行时表格。
    for(size_t action=0;action<actions;++action) {
        const auto dest=id(action);
        offset=starts[action];
        for(uint16_t frame=0;frame<counts[action];++frame)
            for(auto& capsule:poses_[dest][frame]) capsule=DecodeBone(payload,offset);
        counts_[dest]=counts[action];
    }
    return true;
}

// frame 可以持续递增，取模后会在该动作帧表中循环。返回的是动作库自有姿态的引用，不能在销毁库后继续访问。
const AnimPose& SimAnimLibrary::Sample(AnimId action, std::uint16_t frame) const {
    const auto index = static_cast<std::size_t>(action);
    assert(index < kActions);
    return poses_[index][frame % counts_[index]];
}

// 返回这个动作实际装载的帧数。有效动作才可作为下标；同一张定长表里，静止动作可只用 1 帧，跑步可用多帧。
std::uint16_t SimAnimLibrary::FrameCount(AnimId action) const {
    const auto index = static_cast<std::size_t>(action);
    assert(index < kActions);
    return counts_[index];
}

} // namespace sim
