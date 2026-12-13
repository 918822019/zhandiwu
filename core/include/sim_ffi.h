// 从这里看 UE 怎样调用核心。FFI 指跨语言调用接口，ABI 约定函数签名和结构体在内存中的布局。
// UE 按名字从动态库取函数地址；两端要对字段大小和顺序有相同理解。这里的声明可用 C99 读取。
#ifndef SIM_FFI_H
#define SIM_FFI_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#include <cstdint>
extern "C" {
#endif

// 一个整数可以表示多个同时按下的键。用按位或组合，用按位与测试某个键。第 9、10 位保存装备编号的低两位。
enum SimButtonBits {
    SIM_BTN_JUMP = 1u << 0,
    SIM_BUTTON_JUMP = SIM_BTN_JUMP,
    SIM_BTN_CROUCH = 1u << 1,
    SIM_BTN_FIRE_PRIMARY = 1u << 2,
    SIM_BTN_FIRE_EXPLOSIVE = 1u << 3,
    SIM_BTN_RELOAD = 1u << 4,
    SIM_BTN_SPRINT = 1u << 5,
    SIM_BTN_SLIDE = 1u << 6,
    SIM_BTN_SQUAD_SWAP = 1u << 7,
    SIM_BTN_SELECT_WEAPON = 1u << 8,
    SIM_BTN_WEAPON_MASK = 3u << 9,
    // 借用原有 16 位按键中空着的高 5 位。每条指令仍一样大，发包不用多占带宽。
    SIM_BTN_DEPLOY_CONFIRM = 1u << 11,  // 点一次确认。阵亡时部署，存活时申请重新部署。
    SIM_BTN_MANUAL_DEPLOY = 1u << 12,   // 每步都带上它，阵亡后就留在地图等确认，仍可按 Q 换人。
    // 第 13 到 15 位一起存一个编号。先用 MASK 取出这三位，再右移 SHIFT 位就能读出编号。
    // 0 回大本营，1 到 6 选己方据点，7 选最近的存活小队成员身旁。
    SIM_BTN_SPAWN_POINT_SHIFT = 13u,
    SIM_BTN_SPAWN_POINT_MASK = 7u << 13,
    // 单独选装备时复用这三位，和低两位拼成 0 到 31。若同时确认部署，这三位只表示出生点。
    SIM_BTN_WEAPON_HIGH_SHIFT = 13u,
    SIM_BTN_WEAPON_HIGH_MASK = 7u << 13
};

// 模拟内部 Y 朝上，位置单位是米。创建客户端时可指定 UE 使用的 Z 朝上、厘米输出；这个选项只影响导出的渲染坐标。
typedef enum SimCoordSystem {
    SIM_COORD_RH_YUP_METERS = 0,
    SIM_COORD_LH_ZUP_CENTIMETERS = 1
} SimCoordSystem;

enum {
    SIM_MAX_PLAYERS = 64,
    SIM_MAX_BUILDINGS = 16,
    SIM_MAX_PROJECTILES = 256,
    SIM_MAX_FX_EVENTS = 128
};

/* 核心接口 · 每个 60 Hz 物理帧消费一条已量化的指令。
   角度每圈 65536 个单位，yaw 为零时前方是 +Z、右侧是 +X。
   移动量范围是 [-127, 127]，client_tick 从 1 开始。
   view_interp_tick 和 view_interp_alpha_q8 记录输入所见的历史插值帧。 */
typedef struct SimInputCmd {
    uint64_t client_tick;
    // 玩家按键时，屏幕上的远端角色来自哪一步，以及这一步与下一步之间的哪个位置（见下面的 alpha）。服务器可据此查询那时的命中状态。
    uint64_t view_interp_tick;
    uint16_t yaw_q16;
    uint16_t pitch_q16;
    int8_t move_forward_q7;
    int8_t move_right_q7;
    uint16_t button_mask;
    uint8_t view_interp_alpha_q8;
} SimInputCmd;

// 每栋建筑最多 64 块，第 i 位为 1 表示第 i 块还在。比较变动前后的位图就能一次找出本次消失的所有块。
typedef struct SimDestructionDiff {
    uint16_t building_id;
    uint16_t newly_collapsed_count;
    uint64_t prev_alive_mask;
    uint64_t new_alive_mask;
    uint64_t collapsed_piece_mask;
} SimDestructionDiff;

typedef enum SimFxType {
    SIM_FX_MUZZLE_FLASH = 1,
    SIM_FX_IMPACT_WORLD = 2,
    SIM_FX_IMPACT_PLAYER = 3,
    SIM_FX_PLAYER_KILL = 4,
    SIM_FX_BUILDING_BREAK = 5
} SimFxType;

typedef struct SimFxEvent {
    uint8_t fx_type;
    uint8_t hit_zone;     /* 0=环境，1=头部，2=躯干，3=四肢 */
    uint8_t shooter_slot;
    uint8_t target_slot;  /* UINT8_MAX 表示没有角色目标 */
    float pos[3];         /* 快照为右手系米，渲染视图按所选坐标系转换 */
    float normal[3];
} SimFxEvent;

// slot_id 是一局内的角色编号。快照把占用的槽位紧凑排列，数组下标可能和 slot_id 不同；active 的角色也可能正在等待复活。
typedef struct SimPlayerSnapshot {
    uint8_t slot_id;
    uint8_t active;
    uint8_t stance;
    uint8_t ground_status;
    uint8_t health;
    uint8_t anim_id;
    uint16_t anim_frame;
    uint16_t yaw_q16;
    uint16_t pitch_q16;
    float pos[3];
    float vel[3];
} SimPlayerSnapshot;

// 上一步和当前的位置组成一段轨迹。渲染器用两个端点绘制弹道，快照中只列当前有效的弹体。
typedef struct SimProjectileSnapshot {
    float pos[3];
    float prev_pos[3];
} SimProjectileSnapshot;

// 基础特效附带两项命中信息：造成多少伤害，以及服务器为此次判定回看了几步历史。
typedef struct SimBallisticFx {
    SimFxEvent event;
    uint8_t damage;
    uint8_t rewind_ticks;
} SimBallisticFx;

/* 快照坐标始终使用右手坐标系，长度单位为米。确认号为 0 时跳过按输入编号进行的预测对账，仍可接收世界状态和事件。 */
// server_tick 是整局推进到哪一步，ack_client_tick_for_receiver 是此收件人的输入已被处理到哪一步。
// 客户端靠前者排列远端画面，靠后者查找本机当时的预测。各 count 描述本帧有效的数组前缀。
typedef struct SimWorldSnapshot {
    uint32_t server_tick;
    uint32_t ack_client_tick_for_receiver;
    uint32_t player_count;
    SimPlayerSnapshot players[SIM_MAX_PLAYERS];
    uint32_t building_count;
    uint64_t building_alive_masks[SIM_MAX_BUILDINGS];
    uint64_t map_crc64;
    uint32_t projectile_count;
    SimProjectileSnapshot projectiles[SIM_MAX_PROJECTILES];
    uint32_t fx_event_count;
    SimBallisticFx fx_events[SIM_MAX_FX_EVENTS];
} SimWorldSnapshot;

/* SoA 指针由运行时拥有，在下次 tick_and_interpolate 或销毁前保持有效。 */
// SoA 表示同类属性放在同一数组里。第 i 个可见角色的槽号取 player_slot_ids[i]，位置取 player_positions[3*i] 起的三个数。
// 调用方只读这些指针。若画面之外还要保留数据，应在运行时复用缓冲区前复制需要的部分。
typedef struct SimRenderView {
    uint32_t active_player_count;
    const uint8_t* player_slot_ids;
    const float* player_positions;         /* 紧密排列的 XYZ */
    const float* player_quaternions;       /* 紧密排列的 XYZW */
    const uint16_t* player_anim_ids;
    const uint8_t* player_stances;
    const uint8_t* player_health;
    uint32_t active_projectile_count;
    const float* projectile_positions;
    const float* projectile_prev_pos;
    uint32_t destruction_diff_count;
    const SimDestructionDiff* destruction_diffs;
    uint32_t fx_event_count;
    const SimFxEvent* fx_events;
    // 本机预测步号和远端显示步号分开保存。为了平滑网络抖动，远端角色画面可以落后于本机正在预测的时刻。
    uint32_t local_pred_tick;
    uint32_t remote_interp_tick;
    float remote_interp_alpha;
    float camera_pos[3];

    uint32_t building_count;
    const uint64_t* building_alive_masks;
    const uint8_t* fx_damage;
    const uint8_t* fx_rewind_ticks;
    uint32_t submitted_input_count;
    const SimInputCmd* submitted_inputs;  /* 本次生成的实际量化 60 Hz 指令 */
    // 对账调试数据由这里开始。累计回滚次数与最近一次确认的输入步号、重演步数和位置误差分别回答不同的问题。
    uint64_t rollback_count;
    uint32_t last_ack_tick;
    uint32_t last_replayed_ticks;
    float last_position_error_squared;
    bool last_rollback_changed_buildings;
} SimRenderView;

/* Versioned, opt-in gameplay extension. Legacy snapshot and wire sizes are unchanged. */
enum { SIM_MAX_FLAGS = 8 };
typedef enum SimTacticalStance {
    SIM_STANCE_STAND, SIM_STANCE_CROUCH, SIM_STANCE_SPRINT,
    SIM_STANCE_CROUCH_SPRINT, SIM_STANCE_SLIDE, SIM_STANCE_VAULT
} SimTacticalStance;
typedef enum SimWeaponId {
    SIM_WEAPON_ASSAULT, SIM_WEAPON_SNIPER, SIM_WEAPON_SMG, SIM_WEAPON_ROCKET
} SimWeaponId;
// 启用战术玩法后，预测器还要保存跨帧状态。例如判定刚按下蹲键需要上一帧按钮，恢复滑行需要原方向和剩余步数。
typedef struct SimTacticalState {
    float slide_dir[3];
    float vault_start[3], vault_end[3];
    uint16_t previous_buttons, reload_ticks, fire_cooldown, recoil_q16;
    uint8_t stance, slide_ticks, slide_cooldown, vault_ticks;
    uint8_t weapon, ammo, raise_ticks, crouch_tap_ticks;
} SimTacticalState;
// 每个旗点的位置供界面画标记。占领进度从 −100 到 +100，达到负端归队伍 1，达到正端归队伍 0；owner 为 255 表示中立。
typedef struct SimFlagHud {
    float center[3];
    int16_t progress;
    uint8_t owner; /* 0/1, UINT8_MAX neutral */
    uint8_t occupants[2];
} SimFlagHud;
// 一个槽位一行战绩，依次统计击杀、死亡、爆头、占点、破坏建筑。槽号仅在这场对局内标识角色。
typedef struct SimSlotStats {
    uint32_t kills, deaths, headshots, captures, buildings_broken;
} SimSlotStats;
// 界面只读 flags 的前 flag_count 项，stats 则按槽号取。tickets 是两队剩余票数，local_slot_id 指当前由本机操控的角色。
typedef struct SimMatchHudState {
    SimFlagHud flags[SIM_MAX_FLAGS];
    SimSlotStats stats[SIM_MAX_PLAYERS];
    uint16_t tickets[2];
    uint8_t flag_count, winner_team, match_over, local_slot_id;
    uint8_t weapon, ammo, stance;
    uint8_t squad_alive;
    uint16_t reload_ticks, recoil_q16;
} SimMatchHudState;
// 扩展快照保留基础快照，并携带当前操控角色的完整战术状态。HUD（抬头显示）使用其中的旗点、队伍票数等信息。
typedef struct SimTacticalSnapshot {
    SimWorldSnapshot base;
    SimTacticalState local;
    SimMatchHudState hud;
    uint16_t respawn_ticks;
} SimTacticalSnapshot;

// 调用顺序可从 create_with_map 开始，每个渲染帧调用 tick_and_interpolate，退出时 destroy。
// ctx 是不透明句柄。它指向动态库内部维护的对象，宿主只负责保存、传回并在用完后释放。
typedef struct SimClientRuntime SimClientRuntime;
/* The transport may carry this extension alongside the existing codec. */
bool sim_client_ingest_tactical_snapshot(SimClientRuntime* ctx, const SimTacticalSnapshot* snapshot);
bool sim_client_get_match_hud(const SimClientRuntime* ctx, SimMatchHudState* out);


/* Network extensions. Use a fresh context for each connection. A successful
   connect opens the socket; tick_and_interpolate drives the async handshake.
   The standalone socket is closed by destroy. A hot-reloading host should
   attach its own long-lived session so the socket, ACKs and codec baselines
   stay live while the DLL is replaced. All callbacks run on the caller thread. */
#define SIM_DEFAULT_CONNECT_TOKEN UINT64_C(0x42463530)
typedef enum SimClientNetState {
    SIM_NET_OFFLINE = 0, SIM_NET_CONNECTING, SIM_NET_CONNECTED, SIM_NET_REJECTED
} SimClientNetState;

// 每次轮询取得的网络结果，分配前槽号为 255。latest 可以为空；网络层借出的快照指针只在下次轮询前有效。
typedef struct SimClientNetFrame {
    uint8_t assigned_slot; /* UINT8_MAX until accepted */
    const uint64_t* initial_masks; /* SIM_MAX_BUILDINGS entries */
    const SimWorldSnapshot* latest; /* optional; pointers live until the next poll */
} SimClientNetFrame;

// 宿主也可以持有网络连接。核心每帧以 user 为上下文调用 poll 取快照，再用 send_input 交出实际生成的指令。
// 这些回调在调用核心的线程上执行。动态库替换时，宿主可保留套接字并重新挂接回调。
typedef struct SimClientNetHooks {
    void* user;
    SimClientNetState (*poll)(void* user, SimClientNetFrame* frame);
    bool (*send_input)(void* user, const SimInputCmd* cmd);
} SimClientNetHooks;

/* host is a numeric IPv4/IPv6 address or "localhost". */
// 返回成功表示已启动异步连接。宿主继续逐帧推进并查询连接状态，收到服务器接受后才能使用分配的槽号。
bool sim_client_connect_udp(SimClientRuntime* ctx, const char* host, uint16_t port, uint64_t token);
bool sim_client_attach_network(SimClientRuntime* ctx, const SimClientNetHooks* hooks);
/* Additive V2 attachment: legacy frame/hooks layout remains unchanged.
   Called after poll; the optional tactical snapshot must match latest->server_tick. */
typedef const SimTacticalSnapshot* (*SimClientTacticalFetch)(void* user);
bool sim_client_attach_tactical_network(SimClientRuntime* ctx, const SimClientNetHooks* hooks,
                                        SimClientTacticalFetch fetch);
SimClientNetState sim_client_network_state(const SimClientRuntime* ctx);
uint8_t sim_client_local_slot(const SimClientRuntime* ctx);

SimClientRuntime* sim_client_create(uint8_t local_slot_id, SimCoordSystem out_coord_sys);
// map_data 是烘焙后的地图字节；空指针和零长度会选用内置测试场。创建失败返回空指针。
SimClientRuntime* sim_client_create_with_map(uint8_t local_slot_id, SimCoordSystem out_coord_sys,
                                           const void* map_data, size_t map_size);
bool sim_client_load_animation(SimClientRuntime* ctx, const void* anim_data, size_t anim_size);
/* Start an in-process tactical server for a fresh slot-zero client. */
// 本地模式在同进程里另建一个权威世界，接管机器人、计分和命中结算；客户端仍走预测和快照接收流程。
bool sim_client_start_local_match(SimClientRuntime* ctx, const void* map, size_t map_size,
                                  const void* animation, size_t animation_size);
void sim_client_destroy(SimClientRuntime* ctx);
void sim_client_ingest_snapshot(SimClientRuntime* ctx, const SimWorldSnapshot* snapshot);
/* 运行时为每个量化步填写 client_tick 和上一画面所见的 view_interp 时间。
   latest_local_cmd 为 NULL 时不提供新的按键、方向或移动输入。 */
// render_dt 单位为秒，表示距上次画面更新的时间；一次调用可以产生零条、一条或多条固定步长指令。
const SimRenderView* sim_client_tick_and_interpolate(SimClientRuntime* ctx, float render_dt,
                                                     const SimInputCmd* latest_local_cmd);
void sim_client_set_render_options(SimClientRuntime* ctx, bool visual_smoothing, bool remote_interpolation);
uint64_t sim_client_get_map_crc64(const SimClientRuntime* ctx);

/* 热重载字节流用于相同 ABI、坐标模式、本地槽与地图的运行时。 */
// 热重载先查询所需容量，再把客户端状态写入宿主的缓冲区；替换动态库后由新实例恢复。字节流依赖本机结构体布局。
size_t sim_client_serialize_size(const SimClientRuntime* ctx);
bool sim_client_serialize_memory(const SimClientRuntime* ctx, void* out_buf, size_t buf_cap);
bool sim_client_deserialize_memory(SimClientRuntime* ctx, const void* in_buf, size_t buf_len);

// 给界面补充动作和网络状态。动作计时以 60 Hz 模拟步为单位，例如 respawn_ticks 为 60 时约剩 1 秒复活。
typedef struct SimLocalUiExtras {
    uint16_t respawn_ticks;
    uint8_t slide_ticks;
    uint8_t slide_cooldown;
    uint8_t vault_ticks;
    uint8_t fire_cooldown;
    uint8_t can_vault_hint;
    uint8_t squad_next_slot;
    float rtt_ms;
    float rx_kbps;
    float tx_kbps;
    // 这是弱网模拟器累计丢弃的包数；接收和发送速率分别看上方 rx_kbps、tx_kbps（千比特/秒）。
    uint32_t dropped_packets;
} SimLocalUiExtras;

// 把结果写进宿主提供的结构体。rtt_ms 是输入获确认的往返时间，暂时无样本时为负，本地对局为零。
bool sim_client_get_ui_extras(const SimClientRuntime* ctx, SimLocalUiExtras* out);
// 在同一个客户端实例里重开本地对局，复用已保存的地图和动作数据；没有本地对局可重开时返回假。
bool sim_client_reset_local_match(SimClientRuntime* ctx);

// 新内容单独查询，原有快照和网络指令的大小不变。目录可有 64 项，按键能直接选择前 32 项。
enum { SIM_MAX_WEAPONS = 64 };
enum SimWeaponFlags {
    SIM_WEAPON_FLAG_EXPLOSIVE = 1u << 0,
    SIM_WEAPON_FLAG_CAN_BREACH = 1u << 1,
    SIM_WEAPON_FLAG_AUTOMATIC = 1u << 2
};

// 每项与 SWEP v1 的 64 字节记录对应。slug 是以零结尾的英文标识，reserved0 留给以后使用。
typedef struct SimWeaponInfo {
    uint8_t id, flags, ammo, damage;
    uint16_t fire_interval_half_ticks, recoil_q16, reload_ticks, raise_ticks, rpm_display, reserved0;
    float muzzle_speed_mps, drag, headshot_multiplier, limb_multiplier, splash_radius_m;
    uint32_t slug_fnv1a_32;
    char slug[24];
} SimWeaponInfo;

// 和 SimMatchHudState 一样，旗点始终用模拟坐标（米，Y 朝上），不跟随渲染坐标设置。
// 两个标识各占 64 字节，短串补零。恰好 64 字节时没有结束符，读取时最多取 64 字节。
typedef struct SimMapInfo {
    uint16_t format_version, static_count, building_count, reserved0;
    uint64_t crc64;
    uint8_t flag_count, spawn_zone_count, local_spawn_count, reserved1;
    char theme_id[64];
    char default_mode[64];
    float flag_centers[SIM_MAX_FLAGS][3];
    float flag_radii[SIM_MAX_FLAGS];
} SimMapInfo;

// 推荐在开始对局前加载。查询时由调用者提供输出空间，返回后可直接保留副本。
bool sim_client_load_weapons(SimClientRuntime* ctx, const void* weapon_data, size_t weapon_size);
uint32_t sim_client_get_weapon_count(const SimClientRuntime* ctx);
bool sim_client_get_weapon_info(const SimClientRuntime* ctx, uint8_t weapon_id, SimWeaponInfo* out);
uint64_t sim_client_get_weapons_crc64(const SimClientRuntime* ctx);
bool sim_client_get_map_info(const SimClientRuntime* ctx, SimMapInfo* out);

#ifdef __cplusplus
}
#endif

#endif
