#pragma once

// ============================================================================
// 文件导读：模拟核心总入口 SimWorld（60 Hz 确定性物理与战术玩法世界）
// ----------------------------------------------------------------------------
// 无论是独立服务器还是本机预测，底层跑的都是这个类：
//   - 服务端每 1/60 秒调一次 StepServer() 结算全部 64 人的移动、弹道、破坏与占点。
//   - 客户端每 1/60 秒调一次 StepClientLocal() 只预测本机角色的移动与武器手感。
// ============================================================================

#include "sim/ballistics.hpp"
#include "sim/sim_map.hpp"
#include "sim/weapon_catalog.hpp"
#include <array>
#include <memory>
#include <span>

namespace sim {

// ============================================================================
// 结构体 1：局内规则配置表（一局共用一份，时间统一用 60Hz 帧数表示）
// ============================================================================
struct MatchRuleset {
    std::uint16_t starting_tickets = 200;     // 双方开局初始兵力值（票数），先归零的一方判负
    std::uint16_t bleed_interval_ticks = 60;  // 占点优势方让敌方掉票的时间间隔（单位：帧，60 帧 = 每 1 秒掉一次票）
    std::uint16_t respawn_ticks = kRespawnTicks; // 玩家阵亡后的自动复活等待时长（单位：帧，默认沿用常量如 180 帧 = 3 秒）
    std::uint16_t redeploy_ticks = 60;        // 手动重新部署/切换复活点时的等待时长（单位：帧，60 帧 = 1 秒）
    bool friendly_fire = false;               // 是否开启友军伤害（false = 打队友不掉血，true = 会误伤队友）
    float capture_radius_m = 0.0f;            // 占领据点的有效半径（单位：米；填正数覆盖所有据点，填 0 表示沿用地图自带半径）
    std::uint8_t squad_size = 4;              // 每个战斗小队的人数上限（默认 4 人一个小队）
};

// ============================================================================
// 类 2：核心物理与玩法世界 SimWorld（通过 Pimpl 隐藏 Jolt 物理引擎细节）
// ============================================================================
class SimWorld {
public:
    // 类型别名：长度固定为 kMaxPlayers(64) 的输入数组，下标 0..63 对应场上每个角色槽位这一帧的按键指令
    using PlayerInputs = std::array<SimInputCmd, kMaxPlayers>;

    // 固定物理时间步长常量：每秒严格推进 60 帧，每帧 1/60 秒（约 16.6667 毫秒）
    static constexpr float kFixedDeltaTime = 1.0f / 60.0f;

    // --- 构造、析构与所有权控制 ---

    // 构造函数 1（使用内置默认测试场地）
    // @param config : 世界与角色初始化配置（胶囊体半径/身高、移速、跳速、出生点等，不传则用默认值）
    explicit SimWorld(const WorldConfig& config = {});

    // 构造函数 2（从外部二进制地图包创建世界）
    // @param config    : 世界与角色初始化配置
    // @param map_bytes : 只读的 .simmap 地图二进制字节视图（构造完成后调用方即可释放原始内存，解析失败会抛异常）
    SimWorld(const WorldConfig& config, std::span<const std::byte> map_bytes);

    // 析构函数：释放内部的物理世界与所有刚体（实现写在 .cpp 里以配合 Pimpl）
    ~SimWorld();

    // 禁止拷贝整个物理世界（避免误复制几十 MB 物理状态），只允许通过移动语义转移所有权
    SimWorld(const SimWorld&) = delete;
    SimWorld& operator=(const SimWorld&) = delete;
    SimWorld(SimWorld&&) noexcept;
    SimWorld& operator=(SimWorld&&) noexcept;

    // --- 核心 60Hz 时间推进接口 ---

    // 单人测试步进：往前推 1/60 秒（主要兼容早期单角色测试）
    // @param input : 0 号角色的本帧按键输入（要求 input.client_tick 必须等于当前帧号 + 1）
    void Step(const SimInputCmd& input);

    // 服务端权威步进：往前推 1/60 秒，统一结算全场 64 人移动、子弹飞行、建筑坍塌与占点
    // @param inputs : 长度 64 的按键数组，依次装有 0..63 号槽位这一帧的操作指令
    void StepServer(const PlayerInputs& inputs);

    // 客户端本地预测步进：沿用与服务端完全相同的移动规则，但只算本机玩家这 1 个人
    // @param local_slot_id : 本地玩家自己所在的槽位编号（范围 0..63）
    // @param input         : 本地玩家这一帧的按键指令
    void StepClientLocal(std::size_t local_slot_id, const SimInputCmd& input);

    // --- 角色状态读取与回档（时光倒流） ---

    // 读取 0 号槽位角色当前帧的快照拷贝（修改返回值不会影响世界内部）
    [[nodiscard]] CharacterState GetCharacterState() const;

    // 读取指定槽位角色当前帧的快照拷贝
    // @param slot_id : 目标角色槽位编号（必须小于 kMaxPlayers，即 0..63）
    [[nodiscard]] CharacterState GetCharacterState(std::size_t slot_id) const;

    // 将历史快照强制写回 0 号角色（用于预测回滚），并根据当前地形重建脚底接触状态
    // @param state : 要恢复到的目标角色状态（含帧号、坐标、速度、姿态等）
    void SetCharacterState(const CharacterState& state);

    // 将历史快照强制写回指定槽位角色，并重建脚底接触状态
    // @param slot_id : 要回档的目标角色槽位编号（0..63）
    // @param state   : 要恢复到的目标角色状态
    void SetCharacterState(std::size_t slot_id, const CharacterState& state);

    // --- 弹道事件、动作包与武器目录 ---

    // 获取全场 256 发定长子弹池的只读视图（需检查每发子弹的 active 字段；下一次 StepServer 后失效）
    [[nodiscard]] std::span<const ProjectileState, kMaxProjectiles> Projectiles() const;

    // 获取本帧实际产生的弹道命中/开火/爆炸事件只读视图（下一次 StepServer 后清空刷新）
    [[nodiscard]] std::span<const BallisticEvent> BallisticEvents() const;

    // 加载 10 骨骼动作命中姿态包（必须在首次 StepServer 之前调用）
    // @param bytes : 内存中的 .simanim 二进制文件字节视图；返回 true 表示加载成功
    [[nodiscard]] bool LoadAnimationPack(std::span<const std::byte> bytes);

    // 从二进制字节加载武器参数表（必须在第一步之前调用，失败则保留旧表）
    // @param bytes : 内存中的 .simwep 武器包二进制字节视图；返回 true 表示加载成功
    [[nodiscard]] bool LoadWeaponPack(std::span<const std::byte> bytes);

    // 直接传入已解析好的武器目录对象（同样只在第一步前允许更换）
    // @param catalog : 已经过校验的武器目录结构；返回 true 表示设置成功
    [[nodiscard]] bool SetWeaponCatalog(const WeaponCatalog& catalog);

    // 查询当前已加载的武器种类总数
    [[nodiscard]] std::size_t WeaponCount() const;

    // 按编号读取某把武器的详细参数（初速、射速、伤害、风阻等）
    // @param id : 武器索引编号（0 .. WeaponCount()-1）
    [[nodiscard]] const WeaponSpec& WeaponAt(std::size_t id) const;

    // 获取当前武器表的 CRC64 校验指纹（用于双端核对武器数值是否一致）
    [[nodiscard]] std::uint64_t GetWeaponsCRC64() const;

    // --- 地图元数据与可破坏建筑掩码 ---

    // 获取初始地图数据的 CRC64 校验指纹（进房握手时防客户端/服务端加载了不同地图）
    [[nodiscard]] std::uint64_t GetMapCRC64() const;

    // 获取当前加载地图的格式版本号
    [[nodiscard]] std::uint16_t GetMapVersion() const;

    // 获取地图中不可破坏的静态碰撞块总数
    [[nodiscard]] std::size_t MapStaticCount() const;

    // 获取地图中可破坏建筑的总栋数（上限 16 栋）
    [[nodiscard]] std::size_t BuildingCount() const;

    // 获取地图美术主题标识字符串（旧格式地图无此信息时返回空串）
    [[nodiscard]] const char* MapThemeId() const;

    // 获取地图推荐的默认玩法模式名称（旧格式地图返回空串）
    [[nodiscard]] const char* MapDefaultMode() const;

    // 获取地图预设的占领据点（旗帜）列表只读视图
    [[nodiscard]] std::span<const MapFlag> MapFlags() const;

    // 获取地图预设的队伍出生区域列表只读视图
    [[nodiscard]] std::span<const MapSpawnZone> MapSpawnZones() const;

    // 获取地图预设的本地/单机测试出生点列表只读视图
    [[nodiscard]] std::span<const MapSpawnPoint> MapLocalSpawns() const;

    // 获取当前全部可破坏建筑的存活位图只读引用（每栋楼 1 个 64 位整数；需要存档历史请按值复制）
    [[nodiscard]] const BuildingMasks& GetBuildingMasks() const;

    // 预检查一组建筑位图是否与当前地图结构兼容（防止拿错地图的掩码套用）
    // @param masks : 待校验的建筑存活位图集合；返回 true 表示安全可用
    [[nodiscard]] bool CanApplyBuildingMasks(const BuildingMasks& masks) const;

    // 将世界里的建筑碰撞体状态强制对齐到指定位图（客户端回滚或同步服务器状态时调用）
    // @param masks : 目标建筑存活位图（若不合法会直接忽略，不会只套用一半）
    void ApplyBuildingMasks(const BuildingMasks& masks);

    // 获取本帧新发生的建筑坍塌差异列表（告诉渲染层隐藏哪几块刚塌掉的墙）
    [[nodiscard]] std::span<const SimDestructionDiff> DestructionDiffs() const;

    // 重置局内可破坏建筑与计分板，方便原地重新开测（世界帧号继续递增不归零）
    // @param retained_slot : 重置时保留当前位置的玩家槽位编号（默认保留 0 号玩家不被传回出生点）
    void ResetArena(std::size_t retained_slot = 0);

    // 把当前世界全部角色与建筑状态打包进通用网络快照结构体
    // @param out      : [输出参数] 由调用方提供的快照结构体，本函数负责填满它
    // @param ack_tick : 确认已收到并执行到该收件人的哪一帧客户端输入（由网络会话层传入）
    void WriteSnapshot(SimWorldSnapshot& out, std::uint32_t ack_tick) const;

    // --- 战术玩法配置与 HUD / 快照导出 ---

    // 开启完整战术模式（启用占点掉票、队伍小队、武器道具技能等规则）
    void EnableTacticalGameplay();

    // 应用自定义的局内规则（需在开启战术模式后、首帧模拟前调用）
    // @param ruleset : 包含初始票数、掉票间隔、复活时长、友伤等参数的结构体
    bool ConfigureRuleset(const MatchRuleset& ruleset);

    // 单独修改双方开局初始票数（需在首帧前调用）
    // @param tickets : 新的开局兵力票数
    bool ConfigureTickets(std::uint16_t tickets);

    // 手动覆盖地图上所有占领据点的中心坐标（需在首帧前调用）
    // @param centers : 各个据点旗帜的世界坐标列表（单位：米）
    bool ConfigureFlags(std::span<const Vec3> centers);

    // 配置单个角色槽位的阵营归属与初始主武器（需在首帧前调用）
    // @param slot   : 角色槽位编号（0..63）
    // @param team   : 所属阵营/队伍编号（如 0=蓝队，1=红队）
    // @param squad  : 所属小队编号（同小队成员支持死后切人）
    // @param ai     : 是否由电脑 AI 控制（true=AI 机器人，false=真人玩家）
    // @param weapon : 初始装备的主武器 ID
    bool ConfigureSlot(std::size_t slot, std::uint8_t team, std::uint8_t squad,
                       bool ai, std::uint8_t weapon);

    // 配置单个角色槽位的战术道具与被动技能（只在开局前设置，不占平时网络带宽）
    // @param slot       : 角色槽位编号（0..63）
    // @param gadget_id  : 携带的战术道具编号（0 到 3，如医疗箱、弹药箱、破墙工具等）
    // @param perk_flags : 被动技能位掩码（4 个可自由组合的技能开关位）
    bool ConfigureSlotLoadout(std::size_t slot, std::uint8_t gadget_id, std::uint8_t perk_flags);

    // 查询某个真人玩家当前实际操控的角色槽位（阵亡后附身活着的同小队 AI 时，返回值会变成该 AI 的槽位）
    // @param leader : 原始输入所有者（真人队长）的初始槽位编号
    [[nodiscard]] std::size_t ControlledSlot(std::size_t leader) const;

    // 组装一份包含全局比分、占点进度和个人装备信息的 HUD 显示数据包
    // @param local_slot : 当前实际操控的角色槽位编号
    [[nodiscard]] SimMatchHudState MatchHud(std::size_t local_slot) const;

    // 打包完整的战术快照（包含基础世界快照 + 指定玩家的个人战术 HUD 详情）
    // @param out      : [输出参数] 待填充的战术快照结构体
    // @param ack_tick : 确认已执行到该收件人的客户端输入帧号
    // @param leader   : 收件人的初始槽位编号（内部会自动查找其当前实际控制的角色）
    void WriteTacticalSnapshot(SimTacticalSnapshot& out, std::uint32_t ack_tick,
                               std::size_t leader) const;

    // 仅覆写战术快照里“因人而异的个人详情部分”（同一帧群发 64 人时，公共基础部分只需写一次，再循环调此函数省算力）
    // @param out    : [输出参数] 已填好公共基础数据的战术快照结构体
    // @param leader : 当前收件人的初始槽位编号
    void WriteTacticalDetails(SimTacticalSnapshot& out, std::size_t leader) const;

    // --- 动态库秒级热重载专用：本地物理内部状态备份 ---

    // 单角色本地 Jolt 底层物理草稿（接触点、法线等）的固定预留字节数上限：32 KB
    static constexpr std::size_t kLocalPhysicsBytes = 32768;

    // ========================================================================
    // 嵌套结构体 3：本地物理底层细节存档盒（专供热重载 DLL 时无损衔接手感）
    // ========================================================================
    struct LocalPhysicsState {
        std::uint32_t size = 0;                            // data 数组里实际写入的有效字节长度
        std::array<std::byte, kLocalPhysicsBytes> data{};  // 定长 32KB 原始字节缓冲区，零动态内存分配
    };

    // 将指定槽位在 Jolt 内部的隐藏物理接触状态保存到 state 缓冲区
    // @param slot_id : 要保存的角色槽位编号（0..63）
    // @param state   : [输出参数] 接收二进制物理草稿的存档盒
    void SaveLocalPhysics(std::size_t slot_id, LocalPhysicsState& state) const;

    // 校验存档盒里的数据长度与接触点数量是否合法、是否匹配当前 Jolt 版本布局
    // @param slot_id : 目标角色槽位编号
    // @param state   : 待检查的物理存档盒；返回 true 才允许恢复
    [[nodiscard]] bool IsValidLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state) const;

    // 从存档盒无损恢复指定槽位的 Jolt 内部接触状态（热重载新 DLL 后调用）
    // @param slot_id : 目标角色槽位编号
    // @param state   : 已通过 IsValidLocalPhysics 校验的物理存档盒
    void RestoreLocalPhysics(std::size_t slot_id, const LocalPhysicsState& state);

private:
    // 声明 ClientPredictor（客户端预测器）为友元，只允许它调用下面的私有后门函数
    friend class ClientPredictor;

    // 私有快速血量同步接口：仅修正血量数值，不重建物理碰撞体（避免小伤口触发重量级物理回档）
    // @param slot_id : 目标角色槽位编号
    // @param health  : 服务端权威血量值（0..100）
    void SetPredictedHealth(std::size_t slot_id, std::uint8_t health);

    // Pimpl 前向声明：真正的 Jolt PhysicsSystem、角色池、历史表全藏在 sim_world.cpp 的 Impl 定义里
    struct Impl;

    // 指向内部真实实现对象的独占智能指针（随 SimWorld 销毁自动释放，对外彻底隔离 Jolt 头文件）
    std::unique_ptr<Impl> impl_;
};

} // namespace sim