"""Verify actual rendered offline/lobby startup and the max-ticks settlement path."""
# 这条测试从真实的查看器窗口进入大厅。CTest 依次传入平台和查看器的程序路径。
# 脚本启动平台和查看器，查看器自己登录、选装备、申请匹配，平台再为这局启动专用服务器（独服）。
# 第一关看窗口能否正常入场，第二关看独服到时结束后，平台是否把这一局记到了正确的账号下。
# 离线窗口启动由 CTest 另行调用查看器检查。
import contextlib
import json
import os
import pathlib
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.request

root=pathlib.Path(__file__).resolve().parents[1]
platform,viewer=(pathlib.Path(p).resolve() for p in sys.argv[1:])

# 向系统申请端口 0 就能得到一个空闲号码。平台登录走 TCP，对局数据走 UDP，所以要分别问一次。
def port(kind):
    with socket.socket(socket.AF_INET,kind) as s:
        s.bind(("127.0.0.1",0))
        return s.getsockname()[1]

# 每隔约 0.1 秒调用一次检查函数 fn。刚开服连不上或比赛还没结束都可以再等，
# 一旦检查通过就返回，超过约定秒数仍不通过则报错。
def wait_for(fn,seconds):
    expires=time.monotonic()+seconds
    while time.monotonic()<expires:
        try:
            out=fn()
            if out:
                return out
        except (OSError,urllib.error.URLError):
            pass
        time.sleep(.1)
    raise AssertionError("viewer lobby wait timed out")

# 独服每秒推进 60 步，360 步相当于 6 秒模拟时间。这一轮专门验证达到步数上限后能否结算。
def run():
    http,udp=port(socket.SOCK_STREAM),port(socket.SOCK_DGRAM)
    base=f"http://127.0.0.1:{http}"
    # 请求只发往这次测试在本机启动的平台。登录取得 session_token 后，后续通过请求头查询同一账号的房票。
    def req(path,data=None,token=None):
        h={"Content-Type":"application/json"}
        if token:
            h["Authorization"]="Bearer "+token
        with urllib.request.urlopen(urllib.request.Request(base+"/api/v1/"+path,
            headers=h,data=json.dumps(data).encode() if data is not None else None),timeout=5) as r:
            return json.load(r)
    # 每轮使用新的临时数据库和日志，避免把上一次的战绩误当成本次结果。
    with tempfile.TemporaryDirectory(dir=root/"build",prefix="viewer-lobby-") as temp:
        db=pathlib.Path(temp)/"lobby.sqlite3"
        with open(pathlib.Path(temp)/"platform.log","w+",encoding="utf-8") as log:
            # 平台在后台继续运行。--dedi-arg 后面的参数会交给平台稍后启动的独服。
            p=subprocess.Popen([str(platform),"--listen",f"127.0.0.1:{http}","--db",str(db),
                "--port-min",str(udp),"--port-max",str(udp),"--dedi-arg=--max-ticks","--dedi-arg=360"],
                cwd=root,stdout=log,stderr=subprocess.STDOUT)
            try:
                wait_for(lambda:req("health"),10)
                # --lobby 给出平台地址。--startup-check 要求联网、场景和配装都符合预期的画面累计达到 30 帧。
                # run 会等窗口退出，check=True 让非零退出码立刻变成测试错误。
                subprocess.run([str(viewer),"--lobby",base,"--user","player1","--weapon","1","--startup-check"],
                    cwd=root,check=True,timeout=20,env={**os.environ,"BF_LOBBY_PASSWORD":"local-demo-player1"})
                # 窗口的启动检查退出后，服务端对局仍可能在进行。用同一测试账号轮询匹配状态，等到结算完成再读数据库。
                account=req("auth/login",{"username":"player1","password":"local-demo-player1"})
                token=account["session_token"]
                wait_for(lambda:req("matchmaking/ticket",token=token)["status"]=="finished",15)
                # 直接查 SQLite 文件。要恰好有一场指定地图上持续 360 步的比赛，
                # 还要恰好有一份玩家战绩，属于刚才登录的账号，座位号（slot_id）为 0。
                with contextlib.closing(sqlite3.connect(db)) as c:
                    h=c.execute("select map_crc64,duration_ticks from match_history").fetchall()
                    stats=c.execute("select user_id,slot_id,kills,deaths,headshots,captures,buildings_broken from player_match_stats").fetchall()
                    assert h==[("1220a8a3b0313eac",360)] and len(stats)==1 and stats[0][:2]==(account["user_id"],0)
                    print(f"Viewer lobby max-ticks report PASS: {h}, {stats}")
            finally:
                # 成功或失败都会走到这里，先停平台再从日志开头读出这轮发生的事。
                if sys.platform=="win32" and p.poll() is None:
                    subprocess.run(["taskkill","/PID",str(p.pid),"/T","/F"],capture_output=True)
                elif p.poll() is None:
                    p.terminate()
                p.wait(timeout=8)
                log.seek(0)
                print(log.read())

if __name__=="__main__":
    run()
