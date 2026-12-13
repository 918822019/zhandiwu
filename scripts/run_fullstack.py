"""Real local platform -> dedicated process -> two DLL clients -> SQLite."""
# 这条端到端测试扮演两位玩家，从登录一直查到战绩入库，所有程序都跑在本机。
# 脚本先开平台服务，让它安排房间。两人排齐后，平台启动一台只管这局比赛的服务器（独服）。
# 随后脚本启动一个检查程序，它加载游戏核心动态库（DLL），同时扮演两个联网客户端。
# 读 main 时可以沿着两张入场票往下找，看看最后的战绩有没有记到对应账号上。
import argparse
import contextlib
import json
import pathlib
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[1]
COOKED = ROOT / "cooked_sim_data"
ANIM = COOKED / "bf_tactical.simanim"
MAX_TICKS = 3600


def parameters():
    # 保留原有四个位置参数。地图既可写清单中的编号，也可直接指向其中一个已烘焙的文件。
    parser = argparse.ArgumentParser(description="在临时数据库上验证平台、独服和两个客户端")
    for name in ("platform", "dedi", "client", "dll"):
        parser.add_argument(name, type=pathlib.Path)
    parser.add_argument("--mode", help="模式编号，例如 conquest_blitz")
    parser.add_argument("--map", help="地图编号或 .simmap 文件路径")
    args = parser.parse_args()
    if not args.map:
        return args, "rotterdam_greybox", COOKED / "rotterdam_greybox.simmap", False
    manifest = json.loads((COOKED / "maps_manifest.json").read_text(encoding="utf-8"))
    for entry in manifest["maps"]:
        for key in ("legacy_v1_path", "smap_v2_path"):
            if not entry.get(key):
                continue
            asset = COOKED / entry[key]
            if args.map in (entry["map_id"], entry[key]) or pathlib.Path(args.map).resolve() == asset.resolve():
                if asset.is_file():
                    return args, entry["map_id"], asset, key == "smap_v2_path"
    parser.error(f"找不到清单中的地图 {args.map}")

# 平台用 TCP 收登录等 HTTP 请求，独服用 UDP 收发对局数据。传入 0 让系统为相应协议挑一个空闲端口。
# 离开 with 就释放临时占用，后面启动的程序才能用这个端口。
def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]

# fn 是调用者交来的检查动作。每隔约 0.1 秒试一次，成功就返回，超过时限就报错。
# 这样平台刚启动、暂时连不上时可以等一等。真正的检查错误（AssertionError）会直接传出去。
def wait_for(fn, timeout=30):
    end = time.monotonic()+timeout
    while time.monotonic()<end:
        try:
            result=fn()
            if result:
                return result
        except (OSError, urllib.error.URLError):
            pass
        time.sleep(.1)
    raise AssertionError("timeout waiting for condition")

# 前半段向平台要房间，后半段让两个客户端入场，最后从日志和数据库两头核对结果。
def main():
    args, map_id, asset, use_v2 = parameters()
    # 旧灰盒用例继续验证固定位置的障碍物和动作。其他地图使用自身的据点，客户端会一直等到结算。
    greybox = map_id == "rotterdam_greybox"
    extra = []
    if greybox:
        # 第二名玩家阵亡后会接管队友。给原角色留出七秒复活时间，避免电脑接管后打断翻越回放。
        extra.append("--dedi-arg=--respawn-ticks=420")
    policy = {"min_human_players": 2, "fill_bots": 14}
    if args.map or args.mode:
        extra.extend(["--content-dir", str(COOKED)])
    if args.map:
        extra.extend(["--map-name", map_id])
        policy["map_id"] = map_id
    if use_v2:
        extra.append("--force-map-v2")
    if args.mode:
        extra.extend(["--dedi-arg=--mode", f"--dedi-arg={args.mode}"])
        policy["mode_id"] = args.mode
    http_port, udp_port=free_port(socket.SOCK_STREAM),free_port(socket.SOCK_DGRAM)
    base=f"http://127.0.0.1:{http_port}/api/v1/"
    # 把字典转成双方约定的 JSON 文本发给平台，再把回复解析回来。登录后带上 session_token，
    # 平台就知道是谁在换装备、排队。稍后拿到的 connect_token 则是给独服验明身份的。
    def call(path, body=None, token=None, method=None):
        headers={"Content-Type":"application/json"}
        if token:
            headers["Authorization"]="Bearer "+token
        request=urllib.request.Request(base+path, data=None if body is None else json.dumps(body).encode(),
                                       headers=headers, method=method)
        with urllib.request.urlopen(request, timeout=15) as reply:
            assert reply.status==200
            return json.load(reply)
    # 从烘焙地图头的第 8 字节偏移处读出小端 64 位校验值。平台分发入房凭据时给出同一个地图标识。
    crc=f"{struct.unpack_from('<Q',asset.read_bytes(),8)[0]:016x}"
    # 不在共享构建目录或平台目录下建库。独立运行脚本时也能退回系统临时目录。
    scratch = ROOT / "build_w10_net"
    with tempfile.TemporaryDirectory(prefix="fullstack-",dir=scratch if scratch.is_dir() else None) as td:
        temp=pathlib.Path(td)
        db=temp/"match.sqlite3"
        with (temp/"platform.log").open("w+",encoding="utf-8") as log:
            # Popen 启动平台后立即往下走。--dedi-bin 告诉平台从哪里启动独服，
            # 每个 --dedi-arg 都会转交给独服，包括地图、时间上限和双方的初始兵力。
            proc=subprocess.Popen([str(args.platform.resolve()),"--listen",f"127.0.0.1:{http_port}",
                "--db",str(db),"--dedi-bin",str(args.dedi.resolve()),"--port-min",str(udp_port),
                "--port-max",str(udp_port),"--map-crc64",crc,
                "--dedi-arg=--map",f"--dedi-arg={asset}","--dedi-arg=--anim",f"--dedi-arg={ANIM}",
                "--dedi-arg=--max-ticks",f"--dedi-arg={MAX_TICKS}",
                "--dedi-arg=--tickets",f"--dedi-arg={60 if greybox else 12}",
                "--dedi-arg=--spawn-preset","--dedi-arg=objectives",*extra],stdout=log,stderr=subprocess.STDOUT)
            try:
                # 先等平台能响应，再让两人各选一套装备。开局要两位真人，所以第一人应在排队，
                # 第二人加入后才应就绪。这里每条 assert 都是一个预期，实际值不符就让测试失败。
                wait_for(lambda:call("health"))
                accounts=[call("auth/login",{"username":f"test-{i}","password":"local-e2e"}) for i in range(2)]
                sessions=[a["session_token"] for a in accounts]
                for i,weapon in enumerate((1,3)):
                    assert call("loadout",{"primary_weapon_id":weapon,"gadget_id":0,"perk_flags":0},
                                sessions[i],"PUT")["primary_weapon_id"]==weapon
                    queued=call("matchmaking/enqueue",policy,sessions[i])
                    assert queued["status"]==("queued" if i==0 else "ready")
                # 两张入场票应指向同一局、同一个独服进程。槽号像座位号，两人各占一席，各拿自己的连接凭据。
                tickets=[call("matchmaking/ticket",token=s) for s in sessions]
                assert all(t["status"]=="ready" and t["map_crc64"]==crc and t["server_port"]==udp_port
                           and t["numa_node"]>=0 for t in tickets),tickets
                assert tickets[0]["match_id"]==tickets[1]["match_id"]
                assert tickets[0]["process_id"]==tickets[1]["process_id"]
                assert [t["slot_id"] for t in tickets]==[0,1]
                assert [t["assigned_weapon"] for t in tickets]==[1,3]
                assert tickets[0]["connect_token"]!=tickets[1]["connect_token"]
                if args.mode:
                    assert all(t.get("mode_id", args.mode) == args.mode for t in tickets), tickets
                # 把两个账号的凭据交给使用真实 DLL 的局内驱动程序。客户端返回成功之后，脚本继续等平台确认该局结束。
                client_result=subprocess.run([str(args.client.resolve()),str(args.dll.resolve()),str(asset),str(ANIM),str(udp_port),
                                tickets[0]["connect_token"],tickets[1]["connect_token"],crc,
                                *([] if greybox else ["--check-final"])],timeout=25)
                assert client_result.returncode==0,"DLL clients failed"
                # 客户端退出和平台收完战报可能相隔几秒。任一入场票为 failed 就报错，
                # 两张都变成 finished 后，wait_for 才会放行。
                def finish():
                    states=[call("matchmaking/ticket",token=s)["status"] for s in sessions]
                    assert "failed" not in states,states
                    return all(s=="finished" for s in states)
                wait_for(finish,70)
                log.seek(0)
                # 日志里的 tickets 是两队的剩余兵力。这里要看到恰好一份被接受的战报，
                # 且有一方兵力归零。下方还会查比赛是否在步数上限之前正常结束。
                lines=[line for line in log.read().splitlines() if "Match report accepted (200 OK)" in line]
                assert len(lines)==1 and "| tickets=" in lines[0]
                tickets_final=lines[0].split("| tickets=",1)[1].split(" |",1)[0]
                assert "0" in tickets_final.split(":"),tickets_final
                final_report=json.loads(lines[0].split(" | report=",1)[1])
                if args.mode:
                    assert final_report["mode_id"] == args.mode
                # 最后从 SQLite 直接读回对局和角色统计，与独服提交的战报逐字段对照，检查结算确实保存到了数据库。
                with contextlib.closing(sqlite3.connect(db)) as conn:
                    assert conn.execute("pragma integrity_check").fetchone()==("ok",)
                    rec=conn.execute("select match_id,map_name,map_crc64,winner_team,duration_ticks from match_history").fetchall()
                    assert len(rec)==1 and rec[0][:3]==(tickets[0]["match_id"],map_id,crc)
                    assert rec[0][3] in (0,1) and 0<rec[0][4]<MAX_TICKS
                    stats=conn.execute("select match_id,user_id,slot_id,kills,deaths,headshots,captures,buildings_broken from player_match_stats order by slot_id").fetchall()
                    assert len(stats)==2
                    for i,row in enumerate(stats):
                        assert row[:3]==(tickets[0]["match_id"],accounts[i]["user_id"],i)
                        assert all(v>=0 for v in row[3:]) and row[5]<=row[3]
                    assert rec[0]==tuple(final_report[k] for k in ("match_id","map_name","map_crc64","winner_team","duration_ticks"))
                    keys=("user_id","slot_id","kills","deaths","headshots","captures","buildings_broken")
                    expected=[(final_report["match_id"],)+tuple(row[k] for k in keys) for row in final_report["player_match_stats"]]
                    assert stats==expected,(stats,expected)
                    # 按上面 SELECT 的列顺序，玩家 0 应有击杀、爆头和占点，玩家 1 应有阵亡和建筑破坏。
                    if greybox:
                        assert stats[0][3]>=1 and stats[0][5]>=1 and stats[0][6]>=1,stats
                        assert stats[1][4]>=1 and stats[1][7]>=1,stats
                    else:
                        assert stats[0][6] >= 1, stats
                    print(f"PASS SQLite match {rec}, stats {stats}; process reaped with exit 0")
            finally:
                # 即使中途超时或断言失败，也要关掉平台、打印这轮的日志。Windows 上 /T 同时结束其子进程。
                if sys.platform=="win32" and proc.poll() is None:
                    subprocess.run(["taskkill","/PID",str(proc.pid),"/T","/F"],capture_output=True)
                elif proc.poll() is None:
                    proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
                log.seek(0)
                print(log.read())

if __name__=="__main__":
    main()
