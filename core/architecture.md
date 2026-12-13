# 从一次按键读懂模拟核心

先看 [SimWorld 的公开接口](include/sim/sim_world.hpp) 和 [每步的执行顺序](src/world/sim_world.cpp)。一个世界保存一局地图、角色和比分。槽号是角色在数组中的位置，步号是模拟已经前进的次数。两者用处不同，例如第 120 步可以同时更新 64 个槽。

## 客户端这一帧做什么

从 [C 接口](src/ffi/client_ffi_exports.cpp)的 `sim_client_tick_and_interpolate` 跟到[客户端运行时](src/ffi/client_runtime.cpp)的 `TickAndInterpolate`。宿主通过这些 C 函数使用 C++ 模拟，只需保存核心创建的 `SimClientRuntime*`。内部的物理对象始终由核心管理。

1. `PollNetwork` 收取服务器结果。`Ingest` 先校验整份快照，再把本机角色交给预测器，其他角色交给插值器。
2. `Advance` 累积这次画面经过的秒数。每够 1/60 秒就执行一步，余数留给下一帧。如果屏幕每秒刷新 120 次，通常两帧画面才推进一步。短按动作可以暂存到下一步。
3. [预测器](src/client/client_predictor.cpp) 先按本机输入计算位置。假设本机已走到第 12 步，服务器只确认到第 10 步。需要纠正时，先恢复第 10 步的权威状态，再重演第 11、12 步。
4. `Publish` 把本机预测结果和[远端插值](src/client/remote_interpolator.cpp)放进同一份画面。插值是在两个已知时刻之间估算中间位置，能让远端角色在两次收包之间继续平滑移动。

### 界面应该读哪一份数据

| 画面需要的信息 | 读取入口 | 容易弄混的地方 |
| --- | --- | --- |
| 角色位置、动作和特效 | `sim_client_tick_and_interpolate` 返回的 `SimRenderView` | 数组按本帧可见角色紧凑排列。用 `player_slot_ids[i]` 找到第 i 行对应的角色。数组由核心复用，跨帧保留时要复制。 |
| 票数、旗点、计分板 | `sim_client_get_match_hud` | 全局结果以服务器为准。战术数据尚未就绪时返回 false。 |
| 本机姿态、弹药和换弹进度 | 同一份 HUD | [共用的显示规则](src/client/player_presentation.hpp)用本机预测值更新个人字段，保留最近一次收到的比分。换人后按 `local_slot_id` 找当前角色。 |
| 翻越提示、复活倒计时和网络读数 | `sim_client_get_ui_extras` | [翻越提示](src/client/client_vault_hint.cpp)会检查当前建筑位图。实际动作由世界判定。队员编号 255 表示没有候选，负的往返时间表示尚无测量值。 |

## 服务器怎样结算一步

服务端每次调用 `StepServer` 都推进 1/60 秒。[单机对局](src/ffi/local_match_host.cpp)在同一进程里另建一个世界执行这条路径。按下面的顺序读，就能看到各个子系统如何交接数据。

| 顺序 | 入口 | 这一阶段改变什么 |
| --- | --- | --- |
| 1 | [PrepareTacticalInputs](src/world/tactical_rules.cpp) | 战术模式先处理手动换人，再把真人和电脑输入分配到实际操控的角色。 |
| 2 | [StepSlot](src/world/character_locomotion.cpp) | 依槽号检查复活、移动、姿态与碰撞，每个存活角色移动后处理本步动作。 |
| 3 | [RecordHistory 和 StepProjectiles](src/world/combat_ballistics.cpp) | 存入当前姿态，按输入记录的时间偏移查询历史，写出游戏事件与建筑变化。 |
| 4 | [SwapSquads 和 TickFlags](src/world/tactical_rules.cpp) | 处理倒地后的自动换人，按双方在场人数推进占点，结算票数和胜负。 |
| 5 | [RefreshLiveContacts](src/world/character_locomotion.cpp) 和 [WriteSnapshot](src/world/sim_world.cpp) | 若建筑发生变化，先刷新角色接触并重记本步姿态。调用方随后可提取该步快照。 |

[世界协调器](src/world/sim_world.cpp)中的 `Impl` 按顺序创建物理场、角色、战术规则和战斗系统。公开接口只持有指向它的指针，这种写法叫 Pimpl。[物理场](src/world/jolt_physics_host.hpp)的第一个成员负责初始化 Jolt，所有角色和刚体释放完毕后才会销毁它。

## 三种历史记录如何区分

| 保存位置 | 记录单位 | 查找依据 |
| --- | --- | --- |
| [本机预测](include/sim/client_predictor.hpp) | 最近 128 步的本机输入与状态 | 服务器确认的客户端输入步号 |
| [角色姿态](include/sim/ballistics.hpp) | 32 行，每行最多 64 个角色 | 服务器步号减去回看步数，最多回看 9 步 |
| [网络会话](net_transport/src/game_session.cpp) | 每个会话的 64 格已解码快照 | 对端确认的服务器步号，格子已被覆盖时不能继续用旧基准 |

这些数组都循环使用。例如 64 格的历史中，第 100 步和第 164 步都落在第 36 格。会话层要核对格中保存的完整步号，才能用它解释下一份差量。

## 从会话到网络

- [轨道 A](net_transport/track_a_codec) 把输入和快照编码为字节。AOI 指玩家当前关注的空间范围，编码时优先安排附近或视线前方的角色。
- [轨道 B](net_transport/track_b_channel_udp) 提供可靠通道与快速通道。握手和初始建筑状态需要可靠送达，下一步就会更新的位置和输入走快速通道。弱网回环可在同一进程复现延迟与丢包。
- [轨道 C](net_transport/track_c_gns) 通过同一套传输接口接入可选的 GameNetworkingSockets。构建配置会注明使用真实库还是进程内模拟实现。
- [轨道 D](net_transport/track_d_dedi_hotreload) 管理专服节拍和客户端热重载。影子复制让宿主加载单独的 DLL 副本，原文件可继续更新。替换时先保存状态，再用新实例恢复。新版本加载失败时可从旧副本恢复。

## 改动后怎样检查

在工程根目录按目标构建。下面的命令只构建核心、无头程序、专服与网络测试。直接执行 Track D 时可用环境变量 `TRACK_D_TEST_SCRATCH_DIR` 指定已有的可写临时目录。

```powershell
cmake --build build --target sim_core bf_core headless_bots bf_dedi_svr test_game_session test_track_a test_track_b test_track_c test_track_d
.\build\headless_bots.exe --fast --ticks 180
.\build\headless_bots.exe --prediction-check
.\build\headless_bots.exe --slots-interp-check
.\build\headless_bots.exe --ballistics-rewind-check
.\build\headless_bots.exe --destruction-ffi-check
.\build\headless_bots.exe --net-64p-check
.\build\headless_bots.exe --tactical-gameplay-check
.\build\test_game_session.exe
.\build\test_track_a.exe
.\build\test_track_b.exe
.\build\test_track_c.exe
.\build\test_track_d.exe
```

逐项查看退出码和输出。相同输入重演后，浮点数的二进制位应完全一致。稳态分配计数从初始化或预热结束后开始，目标为零。C99 调用检查由 `headless_bots` 的构建和 `--destruction-ffi-check` 覆盖。
