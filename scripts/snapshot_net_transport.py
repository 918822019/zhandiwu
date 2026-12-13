"""Generate or check the complete UTF-8 module 3 source snapshot."""
# 想知道联机测试背后发生了什么，可以先看下方 GUIDE，再按行号找到对应的网络代码。
# 这里的“快照”是一份带行号的源码合集，和游戏中通过网络传给客户端的世界状态快照用途不同。
# 这个脚本只处理文件。想了解如何直连独服，请看 run_udp_duel.py。
# run_fullstack.py 演示从平台匹配到战绩入库的全过程，run_viewer_lobby.py 演示如何从真实窗口进大厅。
import argparse
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "core" / "net_transport"
OUTPUT = ROOT / "snapshots" / "net_transport_m3_final.md"

GUIDE = r"""# 模块 3 网络传输层全景学习地图

从一次左键输入开始读。客户端在本地预测一步，将本帧和前两帧的量化输入交给 UDP。独服从冗余包中取出尚未消费的输入，推进权威世界，按每个接收方确认过的快照编码差异。下一次收包时，客户端用自己的输入确认号校正预测，用服务端帧号插值显示其他角色。

| 跟读顺序 | 建议打开 | 追踪的数据 |
| --- | --- | --- |
| 1 · 找到边界 | [网络公共类型](../core/net_transport/include/net_common.hpp)、[C99 接口](../core/include/sim_ffi.h) | `PeerId`、通道、输入和快照。服务端是 peer 0，客户端 peer 1 至 64 对应玩家槽位 0 至 63。 |
| 2 · 看一次入房 | [Track B 会话](../core/net_transport/track_b_channel_udp/dual_channel_session.cpp) | 客户端提交 token 和 MapCRC64。可靠有序通道返回接纳或拒绝，并下发当时的建筑存活掩码。 |
| 3 · 看一次输入与回包 | [游戏会话](../core/net_transport/src/game_session.cpp)、[输入编解码](../core/net_transport/track_a_codec/input_bundle_codec.cpp) | 快速通道发送连续最多三帧输入及最近解码的服务端帧号。服务端按槽位去重，并在下行快照确认已消费的客户端输入。 |
| 4 · 看一次 AOI 编码 | [快照差分](../core/net_transport/track_a_codec/snapshot_delta_codec.cpp) | 入场、离场、倒地、复活与开火等变化具有较高优先级。65 米内或前向半角 30° 范围内的角色优先更新，较远的普通更新分帧发送。双方保存同一份解码后的量化基准。 |
| 5 · 对照两种传输 | [原生 UDP](../core/net_transport/track_b_channel_udp/native_udp_backend.cpp)、[单进程弱网](../core/net_transport/track_b_channel_udp/weaknet_loopback_backend.cpp) | 两个后端共用 Track B 握手和双通道规则。独服走真实套接字，64 人压测走带延迟、抖动和丢包的单进程队列。 |
| 6 · 观察服务端一帧 | [固定节拍](../core/net_transport/track_d_dedi_hotreload/dedi_tick_scheduler.cpp)、[权威帧适配器](../apps/dedi_svr/game_authority.hpp) | 60 Hz 逐槽消费输入、步进物理、更新掩码。常规快照 30 Hz，射击和破坏事件所在帧也可立即发包。 |
| 7 · 跟踪 F5 | [联网钩子](../core/net_transport/src/udp_client_link.cpp)、[DLL 加载器](../core/net_transport/track_d_dedi_hotreload/core_dll_hot_reloader.cpp) | Viewer 宿主持有套接字与网络会话。DLL 运行时保存预测与插值状态，重新加载后附着同一组钩子、恢复检查点，再继续消费同一会话。 |
| 8 · 比较 Track C | [GNS 后端](../core/net_transport/track_c_gns/gns_transport_backend.cpp)、[构建配置](../core/net_transport/track_c_gns/CMakeLists.txt) | 安装 GameNetworkingSockets 时可链接系统库。缺少库时用进程内 shim 验证接口契约。双开试玩使用 Track B 原生 UDP。 |

**物理规则归属**　移动、姿态、实体弹命中、历史回溯与门楼坍塌由 `sim_core` 裁定。[应用适配器](../apps/dedi_svr/game_authority.hpp) 调用公开的 `StepServer` 和 `WriteSnapshot`。网络库从 `SimWorldSnapshot` 与网络数据结构搬运字段，不操作物理世界。建筑存活掩码持续随快照校正，两端在收到权威更新后收敛。网络延迟和丢包仍会影响看到变化的时刻。每个数据报最多 1200 字节，网络拥塞或大量并发特效时，瞬态曳光与特效可被裁减。玩家和建筑状态继续以已确认的基准编码。

## 在 Windows 上双开试玩

当前仓库的 `build` 使用单配置 Release 构建。已有同目录的 `bf_dedi_svr.exe`、`sim_viewer.exe`、`bf_core.dll` 时可直接试玩。在仓库根目录打开三个 PowerShell 终端。依次执行以下命令，等第一个窗口标题显示槽位 0，再启动第二个窗口。

**终端 1 · 启动 16 个服务端机器人，配置 80 ms 往返延迟和 2% 模拟丢包**

```powershell
.\build\bf_dedi_svr.exe --port 27015 --bots 16 --fake-rtt 80 --fake-loss 2
```

**终端 2 和终端 3 · 各运行一次**

```powershell
.\build\sim_viewer.exe --connect 127.0.0.1:27015
```

如只在一台电脑试玩，独服可加 `--loopback-only`，只监听本机回环地址。默认房间 token 用于演示握手。

用 Alt+Tab 切换当前操控窗口。WASD 移动，空格跳跃，Ctrl 蹲伏，移动鼠标瞄准。两名玩家出生时分别在门楼两根柱子前。先左键向对方射击并观察血量，再转向门楼，用右键爆炸弹分别命中两根承重柱。查看两个窗口的缺口。在任一联网窗口按 F5，HUD 会显示重载结果与耗时，另一个窗口继续运行。关闭两个窗口，按 Ctrl+C 停止独服。

**离线沙盘**　直接运行 `.\build\sim_viewer.exe`。需要自行构建时可使用以下命令，在多配置生成器下，三个成品通常位于构建目录的 `Release` 子目录。

```powershell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DSIM_BUILD_VIEWER=ON -DBUILD_TESTING=ON `
  -DSIM_TEST_VIEWER_WINDOWS=ON "-DTRACK_D_TEST_SCRATCH_DIR=$env:TEMP"
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

双窗口回归需要图形桌面和 Python 3。启用 `SIM_TEST_VIEWER_WINDOWS` 后，CTest 会打开两个真实窗口，回放鼠标左右键和 F5，并在两个窗口收到同一份最终掩码后保存 HUD 图像。本机 Track D 的 15 ms 测试在 SSD 临时目录执行，机械盘上的影子 DLL 文件复制会计入耗时。

## 怎样读验收数字

- 单独执行 `.\build\headless_bots.exe --net-64p-check`。1 个权威世界与 64 个含预测、插值的 C99 客户端共用虚拟网络时钟。每个端点应用 RTT 100 ms（单程基准 50 ms）、单程 ±15 ms 抖动和 3% 丢包。180 帧预热完成握手和初始同步，再连续测量 600 帧，相当于 10 秒模拟时间。
- 握手检查同时核验槽位、MapCRC64 和初始掩码。发送带宽包括模拟丢失的数据报、Track B 封装及每包 28 字节 IPv4/UDP 头。分别对每位客户端的 10 秒发送量取平均速率，再检查最忙客户端的下行 ≤250 Kbps、上行 ≤50 Kbps。Kbps 按 1000 bit/s 计算。
- 服务端计时从轮询到压缩广播结束，覆盖输入和物理步进，不包含客户端帧、节拍睡眠或双窗口绘制。600 帧平均值须低于 4000 μs。稳态分配窗口覆盖客户端和服务端，检查当前仿真线程的 C++ 分配和 Jolt 分配计数均为零。
- 本机一次 Release 实测完成 64/64 次握手，最低每客户端解码 282 个快照。下行均值 146.01 Kbps、最高 166.29 Kbps，上行均值 45.85 Kbps、最高 46.07 Kbps，服务端均值 807.41 μs（同轮 MSVC Release 为 646.56 μs），稳态分配 0。耗时受构建和本机负载影响，以当前运行输出为准。

## 全量源码

按相对于仓库根目录的路径排序，包含构建脚本、头文件、实现和测试。每个文件从 0001 独立编号。重新生成用 `python scripts/snapshot_net_transport.py`。只读校验用 `python scripts/snapshot_net_transport.py --check`。
"""


# 先列一份目录，包含网络模块各层子目录里的文件。排序时统一用正斜杠、忽略大小写，
# 这样即使系统列出文件的次序变了，阅读顺序也能保持稳定。
def manifest():
    return sorted((p for p in SOURCE.rglob("*") if p.is_file()),
                  key=lambda p: p.relative_to(ROOT).as_posix().casefold())


# 先放学习导读，再把每个文件排成一段带行号的 Markdown 代码。每段从 0001 开始，
# 方便在编辑器里跳到同一行。返回值依次是 UTF-8 文稿的字节、文件数和源码总行数。
def render():
    blocks = [GUIDE.rstrip()]
    files = manifest()
    total = 0
    for path in files:
        name = path.relative_to(ROOT).as_posix()
        rows = path.read_text(encoding="utf-8").split("\n")
        if rows[-1] == "":
            rows.pop()  # 末尾换行符只是结束最后一行，按换行拆分后多出的空串不算一行。
        total += len(rows)
        lang = {"CMakeLists.txt": "cmake"}.get(path.name, "c" if path.suffix == ".c" else "cpp")
        numbered = [f"{i:04d} | {line}" for i, line in enumerate(rows, start=1)]
        blocks.append("\n".join([f"### `{name}`", "", f"```{lang}", *numbered, "```"]))
    return ("\n\n".join(blocks) + "\n").encode("utf-8"), len(files), total


# 两种模式都会在内存里重新排一遍全文。加 --check 时只比较，不动磁盘上的旧文稿。
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="compare without writing")
    args = parser.parse_args()
    expected, count, lines = render()
    # 不带选项时先写文件，再读回来逐字节核对。文件缺失或内容不同都会让检查失败。
    if not args.check:
        OUTPUT.parent.mkdir(exist_ok=True)
        OUTPUT.write_bytes(expected)
    if not OUTPUT.is_file() or OUTPUT.read_bytes() != expected:
        raise SystemExit("Stale module 3 snapshot")
    print(f"Verified {count} files, {lines} numbered source lines: {OUTPUT.name}")


if __name__ == "__main__":
    main()

