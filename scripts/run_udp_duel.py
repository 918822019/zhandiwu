"""Run the production DLL duel against an isolated dedicated server."""
# 这条测试跳过平台登录和排队，直接在本机开一台单局服务器（独服），让两名玩家用 UDP 连进去。
# CTest 会按下面两种方式之一传入三个参数，第一项都是独服程序的路径。
#   独服、udp_duel_check、核心 DLL 路径       由一个检查程序模拟两个客户端，不开窗口。
#   独服、sim_viewer、--windows               打开两个真实窗口，分别回放操作并验收。
# 从 main 往下读，最后 sys.exit 把结果交还给 CTest，0 表示通过。
from pathlib import Path
from contextlib import ExitStack
import socket
import subprocess
import sys

# Popen 让脚本启动第一个窗口后立刻开第二个。若先等第一个退出，两个玩家就碰不到面了。
# ExitStack 像一张收尾清单，离开 with 时按登记的反序停窗口、关日志，即使等待超时也会执行。
def window_pair(viewer, port):
    with ExitStack() as stack:
        processes = []
        for i in range(2):
            log = stack.enter_context(open(f"m3-window-{i}.log", "w"))
            # --connect 指向同一台独服，--window-check 让每个查看器自己回放键鼠并判断局内结果。
            client = subprocess.Popen([viewer, "--connect", "127.0.0.1:" + port, "--window-check"],
                                      stdout=log, stderr=subprocess.STDOUT)
            stack.callback(stop, client)
            processes.append(client)
        # 先等两个进程各自交出退出码。任何一个返回非零，整组检查就返回 1。
        return int(any(code != 0 for code in [p.wait(timeout=24) for p in processes]))


# 清理回调先看子进程是否仍在运行。需要时终止并等待它退出，避免下一轮测试还留着上次的窗口或进程。
def stop(process):
    if process.poll() is None:
        process.terminate()
        process.wait(timeout=5)


# 两条路线共用一套开服和收尾流程。duel 是本轮的客户端程序，library 决定是否开窗口。
def main(server, duel, library):
    # 独服需要明确的非零端口。先用 0 让系统挑一个空闲端口，离开 with 后让给独服使用。
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
        probe.bind(("127.0.0.1", 0))
        port = str(probe.getsockname()[1])
    # --loopback-only 让独服只接本机连接。即使在同一台电脑上，也要模拟 80 毫秒往返延迟和 2% 丢包。
    process = subprocess.Popen([server, "--loopback-only", "--port", port, "--bots", "16", "--fake-rtt", "80",
                                "--fake-loss", "2", "--max-ticks", "1800"], stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, text=True)
    try:
        # 进程启动后还要等它准备好。独服开始监听才会打印这行，端口对上之后才让客户端连接。
        banner = process.stdout.readline()
        print(banner, end="", flush=True)
        if not banner.startswith("Listening on UDP " + port):
            return 1
        # 同一脚本有两条验收路线。--windows 用两个真实 Viewer 窗口回放输入，其余情况用双客户端检查程序加载核心 DLL。
        if library == "--windows":
            result = window_pair(duel, port)
            # 通过时只打印两份验收摘要，失败时保留每个窗口最后 18 行，方便查出哪一步卡住。
            for i in range(2):
                lines = Path(f"m3-window-{i}.log").read_text(errors="replace").splitlines()
                print("\n".join(lines[-18:] if result else [s for s in lines if s.startswith("Window check:")]))
            return result
        # 无窗口路线直接把检查程序的退出码交给调用者。
        return subprocess.run([duel, library, port], timeout=28).returncode
    # 无论断言、客户端或超时是否导致失败，离开测试时都要停止本次启动的独服并收集剩余日志。
    finally:
        if process.poll() is None:
            process.terminate()
        output, _ = process.communicate(timeout=5)
        print(output, end="")

if __name__ == "__main__":
    sys.exit(main(*sys.argv[1:]))
