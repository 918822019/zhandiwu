#pragma once

// ============================================================================
// 文件导读：单机离线试玩时的“进程内小服务器”（LocalMatchHost）
// ----------------------------------------------------------------------------
// 小白理解：为什么不开独服也能玩鹿特丹？
//   因为 bf_core.dll 里会用这个类再建一个权威 SimWorld 当裁判，把本机玩家和
//   AI 机器人都放进去跑 60 Hz 模拟，再把算好的快照交给客户端预测/渲染层。
// ============================================================================

#include "sim/sim_world.hpp"

#include <memory>
#include <span>
#include <vector>

namespace sim::ffi {

// 单机时多开一个世界充当权威服务器。地图和动作只在开局时复制一次，之后重开直接复用缓存副本。
class LocalMatchHost {
public:
    // 是否正在运行本地单机对局。
    bool Running() const { return match_ != nullptr; }

    // 同步武器目录到预测世界，并缓存起来供后续新开/重开单机对局使用。
    bool SetWeapons(const WeaponCatalog& catalog, SimWorld& prediction);

    // 在旁边预先建好新对局（含地图、动作、Bot 与初始配装）；等客户端吃下第 0 步快照后再调用 Adopt 替换旧局。
    std::unique_ptr<SimWorld> Prepare(std::span<const std::byte> map, std::span<const std::byte> animation,
                                      SimWorld& prediction);

    // 使用上次缓存的地图和动作字节重新准备一局新对局（对应按 F7 或菜单“重开本局”）。
    std::unique_ptr<SimWorld> PrepareRestart() const;

    // 正式接管 Prepare/PrepareRestart 构造好的新权威世界。
    void Adopt(std::unique_ptr<SimWorld> match);

    // 吃入玩家本步输入，推进一步本地权威模拟，并把结果写成战术快照供客户端消费。
    void Step(const SimInputCmd& command, SimTacticalSnapshot& snapshot);

private:
    std::unique_ptr<SimWorld> match_;        // 充当本地服务器的权威模拟世界
    std::vector<std::byte> map_, animation_; // 缓存地图与动作原始字节，重开对局时无需宿主重传
    WeaponCatalog weapons_;                  // 缓存已加载的武器目录
};

// 查找离自己最近且存活的同小队队友槽号（单机与联机都按同一规则生成 Q 键换人提示；无候选返回 255）。
std::uint8_t NearestSquadmate(const SimWorldSnapshot& snapshot, std::uint8_t local_slot, Vec3 position);

} // namespace sim::ffi
