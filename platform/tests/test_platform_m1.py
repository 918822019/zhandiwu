"""编译平台和模拟房间后，用临时数据库验证从登录到结算的完整过程。"""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import argparse
import ctypes
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
CRC = "0123456789abcdef"
MAP = "rotterdam_greybox"
MODE = "conquest_standard"
PASSWORD = "fixture-密码"


# 进程就绪和资源回收都需要真实时间。轮询时用单调时钟设置期限，每次先检查条件，避免固定睡眠把快机器拖慢或在慢机器上误判。
def wait_for(fn, timeout=20):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        result = fn()
        if result:
            return result
        time.sleep(0.04)
    raise AssertionError("timed out waiting for expected state")


# 对普通请求与预期出错的请求都核对 HTTP 状态码，再把 JSON 解成 Python 对象，后面的每项验收就能直接检查字段。
def call(base, path, data=None, method=None, token=None, expected=200, headers=None):
    headers = {"Content-Type": "application/json", **(headers or {})}
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(base + "/api/v1/" + path,
                                 None if data is None else json.dumps(data).encode(),
                                 headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=25) as resp:
            assert resp.status == expected, (path, resp.status, expected)
            return json.load(resp)
    except urllib.error.HTTPError as exc:
        assert exc.code == expected, (path, exc.code, expected, exc.read())
        return json.load(exc)


# 实际读取 HTTP 报文，检查压缩内容能否还原。响应较小或客户端明确拒绝 gzip 时，应直接返回 JSON。
def check_gzip(base, weapons):
    request_ids = set()
    for path, encoding, compressed, expected in (
        ("catalog/weapons", "gzip", True, weapons),
        ("catalog/weapons", "gzip;q=0", False, weapons),
        ("health", "gzip", False, {"status": "ok"}),
    ):
        req = urllib.request.Request(base + "/api/v1/" + path, headers={"Accept-Encoding": encoding})
        with urllib.request.urlopen(req, timeout=25) as resp:
            assert resp.status == 200 and resp.headers.get("X-Content-Type-Options") == "nosniff"
            request_id = resp.headers.get("X-Request-Id")
            assert request_id and request_id not in request_ids
            request_ids.add(request_id)
            assert resp.headers.get("Content-Encoding", "identity") == ("gzip" if compressed else "identity")
            body = resp.read()
            if compressed:
                body = gzip.decompress(body)
            assert (len(body) >= 512) == (path == "catalog/weapons")
            assert json.loads(body) == expected
    print("PASS gzip catalog, identity fallback, request IDs and nosniff")


# 指标必须是可供监控程序直接读取的数字。各阶段只精确核对当时能确定的计数，避免用机器负载作验收条件。
def check_metrics(base, **expected):
    metrics = call(base, "metrics")
    for key in ("uptime_sec", "requests_total", "requests_in_flight", "rate_limited_total",
                "active_sessions", "queued_players", "active_rooms", "matches_started",
                "matches_finished", "matches_failed", "goroutines", "heap_alloc_mb"):
        assert type(metrics[key]) in (int, float) and metrics[key] >= 0, metrics
    assert metrics["goroutines"] > 0 and metrics["requests_total"] >= metrics["requests_in_flight"] >= 1, metrics
    assert all(metrics[k] == value for k, value in expected.items()), (expected, metrics)
    return metrics


# 让系统为本机 TCP 临时监听分配端口，退出 with 就释放探测用的套接字。该端口随后供测试平台的 HTTP 服务使用。
def free_tcp():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


# 房间用 UDP，与平台的 TCP 服务分开探测。这里取得的是当前可用的端口号，真正占住端口的是随后启动的房间。
def free_udp():
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


# 这个上下文管理器为一轮测试启动平台并等待健康检查，yield 期间调用方可发请求；退出该代码块时收回子进程和本轮日志资源。
@contextmanager
def server(binary, room, database, udp, temp, *args):
    port = free_tcp()
    base = f"http://127.0.0.1:{port}"
    log_path = temp / "platform.log"
    with log_path.open("w+", encoding="utf-8") as log:
        process = subprocess.Popen(
            [str(binary), "--listen", f"127.0.0.1:{port}", "--db", str(database),
             "--dedi-bin", str(room), "--port-min", str(udp), "--port-max", str(udp),
             *args], cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        try:
            # 既要确认平台进程没有提前退出，又要能从健康检查拿到回复，才让登录等用例开始。
            def healthy():
                assert process.poll() is None, f"platform exited {process.returncode}"
                try:
                    return call(base, "health")["status"] == "ok"
                except (urllib.error.URLError, TimeoutError):
                    return False
            wait_for(healthy)
            yield base, process
        except BaseException:
            log.flush()
            print(log_path.read_text(encoding="utf-8", errors="replace"))
            raise
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)


# 测试用户名含中文和单引号，实际登录同时覆盖这些字符的传输和入库。
def login(base, i, password=PASSWORD, expected=200):
    return call(base, "auth/login", {"username": f"玩家 O'Neil {i}", "password": password}, expected=expected)


# 使用 Python 标准库独立计算 PBKDF2，防止服务端只换了存储格式，或者把十六进制文本当成了盐的原始字节。
def check_password_hash(stored, password):
    algorithm, rounds, salt, digest = stored.split("$")
    assert (algorithm, rounds) == ("pbkdf2_sha256", "100000")
    assert len(salt) == 32 and bytes.fromhex(salt).hex() == salt
    assert hashlib.pbkdf2_hmac("sha256", password.encode(), bytes.fromhex(salt), 100000).hex() == digest
    return salt


def read_password_hash(database, user_id):
    with closing(sqlite3.connect(database)) as conn:
        return conn.execute("SELECT password_hash FROM accounts WHERE user_id=?", (user_id,)).fetchone()[0]


# 由玩家编号得到可重复的配装，匹配后能检查收到的是否还是自己选择的那一套。
def equip(i):
    # 让 64 个账号覆盖内置的全部道具和 16 种技能组合。
    return {"primary_weapon_id": i % 4, "gadget_id": (i + 1) % 4, "perk_flags": i * 7 % 16}


# 只比较期望中列出的配装字段，服务端额外返回的元数据不会影响断言。
def equal_loadout(got, want):
    assert {k: got[k] for k in want} == want, (got, want)


if os.name == "nt":
    from ctypes import wintypes
    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    SIZE_T = ctypes.c_size_t
    kernel.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.GetProcessAffinityMask.argtypes = [wintypes.HANDLE, ctypes.POINTER(SIZE_T),
                                              ctypes.POINTER(SIZE_T)]
    kernel.GetNumaNodeProcessorMaskEx.argtypes = [wintypes.USHORT, ctypes.c_void_p]
    kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    kernel.WaitForSingleObject.restype = wintypes.DWORD
    kernel.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    kernel.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]

    class GroupAffinity(ctypes.Structure):
        _fields_ = [("mask", SIZE_T), ("group", wintypes.WORD),
                    ("reserved", wintypes.WORD * 3)]


# 从操作系统验证票据中记录的进程和 NUMA 节点。在 yield 前检查房间进程的 CPU 范围，返回后再检查它是否已退出并释放进程资源。
@contextmanager
def room_inspection(ticket):
    pid, node = ticket["process_id"], ticket["numa_node"]
    assert pid > 0 and node >= 0, ticket
    if os.name == "nt":
        handle = kernel.OpenProcess(0x00100000 | 0x0400, False, pid)
        assert handle, ctypes.get_last_error()
        try:
            allowed, system = SIZE_T(), SIZE_T()
            affinity = GroupAffinity()
            assert kernel.GetProcessAffinityMask(handle, ctypes.byref(allowed), ctypes.byref(system))
            assert kernel.GetNumaNodeProcessorMaskEx(node, ctypes.byref(affinity))
            assert allowed.value and allowed.value & ~affinity.mask == 0, (
                hex(allowed.value), hex(affinity.mask))
            yield
            assert kernel.WaitForSingleObject(handle, 5000) == 0
            exit_code = wintypes.DWORD()
            assert kernel.GetExitCodeProcess(handle, ctypes.byref(exit_code)) and exit_code.value == 0
        finally:
            kernel.CloseHandle(handle)
        # 测试自己的观察句柄也已关闭，这时再短暂尝试打开该 PID。确认进程对象真正消失，可以发现负责回收的一方仍持有句柄的问题。
        def gone():
            probe = kernel.OpenProcess(0x0400, False, pid)
            if not probe:
                # 错误码 87 表示这个进程号已经不存在。
                return ctypes.get_last_error() == 87
            kernel.CloseHandle(probe)
            return False
        wait_for(gone, 5)
    else:
        node_cpus = Path(f"/sys/devices/system/node/node{node}/cpulist").read_text().strip()
        cpus = set()
        for part in node_cpus.split(","):
            a, sep, b = part.partition("-")
            cpus.update(range(int(a), int(b if sep else a) + 1))
        assert os.sched_getaffinity(pid) <= cpus
        yield
        wait_for(lambda: not Path(f"/proc/{pid}").exists(), 5)


# 取平台进程持有的系统资源数量作辅助诊断。Windows 数内核句柄，Linux 数打开的文件描述符，因此数字适合在同平台前后对比。
def handle_count(pid):
    if os.name != "nt":
        return len(list(Path(f"/proc/{pid}/fd").iterdir()))
    h = kernel.OpenProcess(0x0400, False, pid)
    assert h
    try:
        count = wintypes.DWORD()
        assert kernel.GetProcessHandleCount(h, ctypes.byref(count))
        return count.value
    finally:
        kernel.CloseHandle(h)


# 故意让两个账号使用不同小队编号。两人都会排队，但分属不同策略，各自达不到开房所需的两人门槛，便于单独检查撤销。
def check_cancellation(base, accounts):
    cancel = "matchmaking/cancel"
    call(base, cancel, method="POST", expected=401)
    for i in range(2):
        token = accounts[i]["session_token"]
        ticket = call(base, "matchmaking/enqueue", {"min_human_players": 2, "squad_id": str(i)},
                      token=token)
        assert ticket["status"] == "queued"
    assert call(base, "rooms") == {"queued_players": 2, "active_rooms": []}
    check_metrics(base, queued_players=2, active_rooms=0)
    first, second = (a["session_token"] for a in accounts[:2])
    assert call(base, cancel, {"session_token": first}) == {"status": "cancelled"}
    # 重复取消时应返回 idle。接下来还检查另一人的票仍是 queued 并且大厅人数只减一，防止误删同批等待的玩家。
    assert call(base, cancel, method="POST", token=first) == {"status": "idle"}
    assert call(base, "matchmaking/ticket", token=first)["status"] == "idle"
    assert call(base, "matchmaking/ticket", token=second)["status"] == "queued"
    assert call(base, "rooms") == {"queued_players": 1, "active_rooms": []}
    assert call(base, cancel, method="POST", token=second) == {"status": "cancelled"}
    assert call(base, "rooms") == {"queued_players": 0, "active_rooms": []}


# 同时核对旧版的五个字段、扩展信息和详情。两个接口都不能把入场凭据发给旁观者。
def check_room(base, ticket, humans, bots, map_id):
    match_id = ticket["match_id"]
    room = {"match_id": match_id, "port": ticket["server_port"], "humans": humans,
            "bots": bots, "map_name": map_id, "server_ip": "127.0.0.1",
            "max_players": 64, "mode_id": ticket["mode_id"], "map_crc64": ticket["map_crc64"],
            "started_at": ticket["started_at"], "status": "ready"}
    assert room["started_at"] > 0 and ticket["max_players"] == 64
    assert call(base, "rooms") == {"queued_players": 0, "active_rooms": [room]}
    assert call(base, f"rooms/{match_id}") == room
    check_metrics(base, queued_players=0, active_rooms=1)


# 从玩家视角验证整个房间生命周期。最早进入的玩家先等待，人数凑齐后应拿到同一房间的不同槽位和入场令牌，结算并退出后端口应可再次绑定。
def match(base, accounts, indices, bots, port, squad=""):
    # 每位玩家用自己的会话提交相同的匹配策略，后面才能检查同一房间内是否给每个人分到了不同的槽号。
    def enqueue(i):
        data = {"session_token": accounts[i]["session_token"],
                "min_human_players": len(indices), "fill_bots": bots, "squad_id": squad}
        return call(base, "matchmaking/enqueue", data)

    # 使用第 i 个账户自己的令牌查询票据，验证各人从排队到就绪或失败的状态变化。
    def ticket(i):
        return call(base, "matchmaking/ticket", token=accounts[i]["session_token"])

    # 第一位玩家重复入队时仍然只占一个位置。
    first = enqueue(indices[0])
    if len(indices) > 1:
        assert first["status"] == "queued", first
        assert enqueue(indices[0])["queued_players"] == 1
        with ThreadPoolExecutor(max_workers=16) as pool:
            list(pool.map(enqueue, indices[1:]))
    tickets = [ticket(i) for i in indices]
    assert all(t["status"] == "ready" for t in tickets), tickets
    assert len({t["match_id"] for t in tickets}) == 1
    assert {t["server_port"] for t in tickets} == {port}
    assert {t["server_ip"] for t in tickets} == {"127.0.0.1"}
    assert {t["map_crc64"] for t in tickets} == {CRC}
    assert {t["mode_id"] for t in tickets} == {MODE}
    if squad:
        assert len({(t["team_id"], t["squad_id"]) for t in tickets}) == 1
    else:
        assert all(t["team_id"] == t["slot_id"] % 2 for t in tickets)
    assert {t["slot_id"] for t in tickets} == set(range(len(indices)))
    tokens = {t["connect_token"] for t in tickets}
    assert len(tokens) == len(indices)
    assert all(len(t) == 16 and 0 < int(t, 16) < 2**64 for t in tokens)
    for i, t in zip(indices, tickets):
        assert t["assigned_weapon"] == equip(i)["primary_weapon_id"]
        assert t["gadget_id"] == equip(i)["gadget_id"] and t["perk_flags"] == equip(i)["perk_flags"]
    with room_inspection(tickets[0]):
        check_room(base, tickets[0], len(indices), bots, MAP)
        assert call(base, "matchmaking/cancel", method="POST",
                    token=accounts[indices[0]]["session_token"]) == {"status": "idle"}
        # 模拟房间会验证重复验票、错误战报和重复战报均被拒绝。
        for i in indices:
            # ready 或 reported 都可能是过渡状态，继续等待；一旦明确收到 failed 就立即报告错误，避免最终只看到无信息的超时。
            def finished():
                t = ticket(i)
                assert t["status"] != "failed", t
                return t["status"] == "finished"
            wait_for(finished)
            assert not ticket(i).get("connect_token")
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as check:
        check.bind(("0.0.0.0", port))  # 房间退出后，原来的端口应当可复用。
    assert call(base, "rooms") == {"queued_players": 0, "active_rooms": []}
    return tickets


# 根据测试房间已知的槽号、比分和完成时间，先独立算出个人每场数据，再累加出生涯总计，以此检验接口输出。
def check_profile(base, account, index, tickets, finish_times):
    matches = []
    for t in tickets:
        slot = t["slot_id"]
        matches.append({
            "match_id": t["match_id"], "map_name": MAP, "map_crc64": CRC,
            "mode_id": MODE, "winner_team": 1, "player_team": t["team_id"], "won": t["team_id"] == 1,
            "duration_ticks": 7200, "finished_at": finish_times[t["match_id"]],
            "slot_id": slot, "kills": slot + 3, "deaths": 2, "headshots": 1,
            "captures": 4, "buildings_broken": 5,
        })
    matches.sort(key=lambda m: m["finished_at"], reverse=True)
    career = {key: sum(m[key] for m in matches)
              for key in ("kills", "deaths", "headshots", "captures", "buildings_broken")}
    career.update(matches=len(matches), wins=sum(m["won"] for m in matches))
    expected = {"user_id": account["user_id"], "username": f"玩家 O'Neil {index}",
                "career": career, "matches": matches}
    token = account["session_token"]
    profile = call(base, "profile/history", token=token)
    assert profile == expected, (profile, expected)
    assert call(base, f"profile/{account['user_id']}") == expected
    assert all(isinstance(m["won"], bool) for m in profile["matches"])
    if matches:
        # 缩短返回列表只应影响最近对局条数。这里沿用之前的完整生涯合计，能发现错误地只统计第一页战绩的实现。
        expected = {**expected, "matches": matches[:1]}
        assert call(base, "profile/history?limit=1", headers={"X-Session-Token": token}) == expected
        assert call(base, f"profile/history?limit=0&session_token={token}") == expected


# 用临时数据库和独立进程模拟真实启动、并发调用与重启，分别验证账户持久化、空闲端口探测、房间资源回收和战报条数。
def test_platform(binary, room, real_dedi):
    with tempfile.TemporaryDirectory(prefix="m1-", dir=ROOT / "tests") as td:
        temp = Path(td)
        database = temp / "platform.sqlite3"
        port = free_udp()
        with server(binary, room, database, port, temp, "--map-crc64", CRC) as (base, _):
            initial = check_metrics(base, active_sessions=0, queued_players=0, active_rooms=0)

            # 并发任务用编号产生可区分的账号和装备，写完即读回核对，后面重启平台后还会再次比较持久化结果。
            def register(i):
                a = login(base, i)
                result = call(base, "loadout", equip(i), "PUT", a["session_token"])
                equal_loadout(result, equip(i))
                return a
            with ThreadPoolExecutor(max_workers=16) as pool:
                accounts = list(pool.map(register, range(64)))
                duplicate = list(pool.map(lambda _: login(base, 0), range(8)))
            assert len({x["user_id"] for x in accounts}) == 64
            assert all(x["user_id"] == accounts[0]["user_id"] for x in duplicate)
            assert len({x["session_token"] for x in duplicate}) == 8
            login(base, 0, "wrong", expected=401)
            call(base, "loadout", expected=401)
            logged_in = check_metrics(base, active_sessions=72, rate_limited_total=0)
            # 每次注册都有登录和保存配装两次调用，另有重复登录、两次鉴权失败和本次指标查询。
            assert logged_in["requests_total"] - initial["requests_total"] == 64 * 2 + 8 + 2 + 1
            with closing(sqlite3.connect(database)) as conn:
                assert conn.execute("PRAGMA journal_mode").fetchone() == ("wal",)
                hashes = conn.execute("SELECT password_hash FROM accounts").fetchall()
                assert len(hashes) == 64 and len(set(hashes)) == 64
                assert len({check_password_hash(h, PASSWORD) for (h,) in hashes}) == 64
            print("PASS 64 concurrent accounts + 8 duplicate logins + unique PBKDF2 salts + WAL")

        # 第一次启动结束后，只在本轮临时库里将一个账号还原为旧版 SHA-256 格式。重启后仍要读回同一份配装。
        old_user = accounts[0]["user_id"]
        salt = "ab" * 32
        legacy = salt + "$" + hashlib.sha256((salt + ":" + PASSWORD).encode()).hexdigest()
        with closing(sqlite3.connect(database)) as conn:
            conn.execute("UPDATE accounts SET password_hash=? WHERE user_id=?", (legacy, old_user))
            conn.commit()
        with server(binary, room, database, port, temp, "--map-crc64", CRC) as (base, proc):
            call(base, "loadout", token=accounts[0]["session_token"], expected=401)
            login(base, 0, "wrong", expected=401)
            assert read_password_hash(database, old_user) == legacy
            check_metrics(base, active_sessions=0, matches_started=0, matches_finished=0, matches_failed=0)
            with ThreadPoolExecutor(max_workers=16) as pool:
                restored = list(pool.map(lambda i: login(base, i), range(64)))
            check_password_hash(read_password_hash(database, old_user), PASSWORD)
            print("PASS legacy hash preserved on failed login and upgraded after successful login")
            for i, a in enumerate(restored):
                assert a["user_id"] == accounts[i]["user_id"]
                equal_loadout(a["loadout"], equip(i))
                equal_loadout(call(base, "loadout", token=a["session_token"]), equip(i))
            accounts = restored
            print("PASS all 64 loadouts and account IDs recovered after restart")
            token = accounts[0]["session_token"]
            call(base, "profile/history", expected=401)
            call(base, "profile/history?limit=oops", token=token, expected=400)
            check_profile(base, accounts[0], 0, [], {})
            check_cancellation(base, accounts)
            print("PASS cancellation, repeat cancellation, queue counts and empty profile")
            call(base, "loadout", {"primary_weapon_id": 4}, "PUT", token, expected=400)
            call(base, "loadout", {"gadget_id": 4}, "PUT", token, expected=400)
            call(base, "loadout", {"perk_flags": 16}, "PUT", token, expected=400)
            call(base, "matchmaking/enqueue", {"min_human_players": 64, "fill_bots": 1},
                 token=token, expected=400)
            # 先由测试故意占住房间要用的 UDP 端口。队列请求应明确失败；退出这个代码块会释放端口，后面的正常匹配还能复用它。
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as occupied:
                if os.name == "nt":
                    occupied.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
                occupied.bind(("0.0.0.0", port))
                call(base, "matchmaking/enqueue", {"min_human_players": 1, "fill_bots": 24},
                     token=token, expected=503)
                assert call(base, "matchmaking/ticket", token=token)["status"] == "failed"
                check_metrics(base, active_rooms=0, queued_players=0, matches_failed=1, matches_started=0)
            print("PASS invalid loadout/queue rejection and occupied-port recovery")
            batches = [match(base, accounts, list(range(64)), 0, port)]
            # 先运行 64 人房间预热，再比较后续串行开房前后的句柄数。
            h0 = handle_count(proc.pid)
            batches.extend([match(base, accounts, [0, 1], 24, port, "friends"),
                            match(base, accounts, [2], 24, port)])
            # 把三场比赛签发的入场令牌放在一起检查，连跨局重复也能发现。
            all_tokens = [t["connect_token"] for batch in batches for t in batch]
            assert len(all_tokens) == len(set(all_tokens))
            # 逐个进程的退出已单独核实。总句柄数还会受到运行时、数据库和网络的影响，只作辅助诊断。
            h1 = handle_count(proc.pid)
            check_metrics(base, active_sessions=64, active_rooms=0, queued_players=0, matches_started=3,
                          matches_finished=3, matches_failed=1, rate_limited_total=0)
            print("PASS metrics for HTTP requests, sessions, queue, active rooms, failed and finished matches")
            print(f"PASS 64/2/1-player matches, unique 64-bit tokens, NUMA affinity, process objects gone, reused port; aggregate handles (diagnostic) {h0}->{h1}")
            with closing(sqlite3.connect(database)) as conn:
                assert conn.execute("PRAGMA integrity_check").fetchone() == ("ok",)
                history = conn.execute("SELECT match_id,map_name,map_crc64,winner_team,duration_ticks FROM match_history").fetchall()
                assert set(history) == {(batch[0]["match_id"], MAP, CRC, 1, 7200) for batch in batches}
                rows = conn.execute("SELECT match_id,user_id,slot_id,kills,deaths,headshots,captures,buildings_broken FROM player_match_stats").fetchall()
                expected = set()
                for batch, indices in zip(batches, [list(range(64)), [0, 1], [2]]):
                    for i, t in zip(indices, batch):
                        s = t["slot_id"]
                        expected.add((t["match_id"], accounts[i]["user_id"], s, s + 3, 2, 1, 4, 5))
                # 第一场有 64 名真人，另外两场有 2 人和 1 人，所以应当恰有 67 条玩家战绩；同时比对内容才能发现分配给错误账号的记录。
                assert len(rows) == 67 and set(rows) == expected
                finish_times = dict(conn.execute("SELECT match_id,finished_at FROM match_history"))
            for i in (0, 1):
                check_profile(base, accounts[i], i, [batches[0][i], batches[1][i]], finish_times)
            print("PASS active room listings, lifetime totals and newest-first match details")
            print("PASS exactly 3 match_history / 67 player_match_stats records; integrity_check=ok")
        if real_dedi:
            # 旧版独服可以报告地图校验值，但没有结算能力，平台不能凭空生成战报。
            with server(binary, real_dedi, database, port, temp,
                        "--dedi-arg=--max-ticks", "--dedi-arg=120") as (base, _):
                acc = login(base, 0)
                t = call(base, "matchmaking/enqueue", {"session_token": acc["session_token"],
                                                        "min_human_players": 1, "fill_bots": 1})
                assert t["status"] == "ready" and len(t["map_crc64"]) == 16
                with room_inspection(t):
                    wait_for(lambda: call(base, "matchmaking/ticket",
                                          token=acc["session_token"])["status"] == "failed")
                print("PASS real bf_dedi_svr startup, CRC, affinity and exit without fabricated report")


# 用单独的临时目录和数据库验证新清单。这样旧流程仍然只接受编号 0 到 3，也不需要等真实地图烘焙完成。
def test_catalog(binary, room):
    with tempfile.TemporaryDirectory(prefix="catalog-", dir=ROOT / "tests") as td:
        temp = Path(td)
        database = temp / "platform.sqlite3"
        content = temp / "content"
        content.mkdir()
        # 和 Go 单元测试共用两份清单。模拟房间不读取二进制文件，校验值只用来区分地图。
        fixtures = ROOT / "internal" / "catalog" / "testdata"
        for name in ("weapons_catalog.json", "maps_manifest.json"):
            shutil.copyfile(fixtures / name, content / name)
        # 在副本里加一个两人小队模式。训练场默认采用它，其他地图仍可主动选择这个模式。
        modes = json.loads((fixtures / "modes_catalog.json").read_text(encoding="utf-8"))
        modes["modes"].append({**modes["modes"][0], "id": "duo", "starting_tickets": 350,
                               "squad_size": 2, "friendly_fire": True})
        (content / "modes_catalog.json").write_text(json.dumps(modes), encoding="utf-8")
        manifest = json.loads((content / "maps_manifest.json").read_text(encoding="utf-8"))
        manifest["maps"][1]["default_mode"] = "duo"
        (content / "maps_manifest.json").write_text(json.dumps(manifest), encoding="utf-8")
        port = free_udp()
        with server(binary, room, database, port, temp, "--content-dir", str(content)) as (base, _):
            # 主菜单在登录前就能查目录。还要检查编号和名称，防止只凑够了条数。
            weapons = call(base, "catalog/weapons")
            check_gzip(base, weapons)
            assert weapons["format"] == "SWEP_CATALOG v1"
            assert [w["id"] for w in weapons["weapons"]] == [0, 1, 2, 3, 4]
            assert weapons["weapons"][4]["slug"] == "lmg_support"
            maps = call(base, "catalog/maps")
            assert maps["format"] == "MAPS_MANIFEST v1" and maps["default_map_id"] == MAP
            map_id, crc = "proving_ground", "fedcba9876543210"
            assert len(maps["maps"]) == 2
            assert {m["map_id"] for m in maps["maps"]} == {MAP, map_id}
            gadgets, perks = call(base, "catalog/gadgets"), call(base, "catalog/perks")
            assert gadgets["format"] == "GADGETS_CATALOG v1"
            assert [g["slug"] for g in gadgets["gadgets"]] == [
                "medkit", "ammo_crate", "frag_grenade", "smoke_grenade"]
            assert perks["format"] == "PERKS_CATALOG v1"
            assert [p["mask"] for p in perks["perks"]] == [1, 2, 4, 8]

            # 先保存第五把武器，再尝试不存在的第六把。失败的请求不能覆盖之前保存的配装。
            account = login(base, 0)
            token = account["session_token"]
            loadout = {**equip(0), "primary_weapon_id": 4}
            equal_loadout(call(base, "loadout", loadout, "PUT", token), loadout)
            call(base, "loadout", {"primary_weapon_id": 5}, "PUT", token, expected=400)
            equal_loadout(call(base, "loadout", token=token), loadout)

            policy = {"min_human_players": 1, "fill_bots": 1}
            call(base, "matchmaking/enqueue", {**policy, "mode_id": "missing"},
                 token=token, expected=400)
            call(base, "matchmaking/enqueue", {**policy, "map_id": "unknown_map"},
                 token=token, expected=400)
            ticket = call(base, "matchmaking/enqueue", {**policy, "map_id": map_id}, token=token)
            assert ticket["status"] == "ready" and ticket["assigned_weapon"] == 4, ticket
            assert ticket["map_id"] == map_id and ticket["map_crc64"] == crc, ticket
            assert ticket["mode_id"] == "duo"
            match_id = ticket["match_id"]
            with room_inspection(ticket):
                check_room(base, ticket, 1, 1, map_id)
                call(base, "matchmaking/enqueue", {**policy, "map_id": map_id, "mode_id": MODE},
                     token=token, expected=409)

                # 房间先提交战报再退出。等票据变为 finished，才能确认平台也完成了收尾。
                def finished():
                    current = call(base, "matchmaking/ticket", token=token)
                    assert current["status"] != "failed", current
                    return current["status"] == "finished"

                wait_for(finished)

        # 平台退出后直接读库，确认战报只写了一次，地图、校验值和玩家也都能对上。
        with closing(sqlite3.connect(database)) as conn:
            history = conn.execute(
                "SELECT match_id,map_name,map_crc64,winner_team,duration_ticks FROM match_history"
            ).fetchall()
            assert history == [(match_id, map_id, crc, 1, 7200)], history
            stats = conn.execute("SELECT match_id,user_id,slot_id,kills FROM player_match_stats").fetchall()
            assert stats == [(match_id, account["user_id"], 0, 3)], stats
        print("PASS 5 weapons, 2 maps, invalid IDs rejected, proving_ground ticket and saved result")

        # 重启后用同一份临时库核对上一场，再让两名好友主动选择模式。
        with server(binary, room, database, port, temp, "--content-dir", str(content)) as (base, _):
            assert call(base, f"matches/{match_id}")["mode_id"] == "duo"
            check_party_match(base, database)


def check_party_match(base, database):
    leader, friend, third = [login(base, i) for i in range(3)]
    a, b, c = [x["session_token"] for x in (leader, friend, third)]
    party = call(base, "party/create", {"mode_id": "duo"}, token=a)
    invitation = {"party_id": party["party_id"]}
    assert party["party_id"] and party["leader_id"] == leader["user_id"]
    joined = call(base, "party/join", invitation, token=b)
    assert joined["members"] == [leader["user_id"], friend["user_id"]]
    assert call(base, "party", token=a) == joined
    assert call(base, "auth/me", token=b)["party"] == joined
    call(base, "party/join", invitation, token=c, expected=409)
    policy = {"mode_id": "duo", "min_human_players": 2}
    assert call(base, "matchmaking/enqueue", policy, token=a)["status"] == "queued"
    second = call(base, "matchmaking/enqueue", policy, token=b)
    first = call(base, "matchmaking/ticket", token=a)
    key = first["match_id"]
    assert first["mode_id"] == "duo" and second["match_id"] == key
    assert first["team_id"] == second["team_id"] and first["squad_id"] == second["squad_id"]
    with room_inspection(first):
        check_room(base, first, 2, 0, MAP)
        # 放弃票后可以重新排队。原房间照常结算，不能把玩家的新票覆盖成已结束。
        assert call(base, "matchmaking/leave", method="POST", token=a)["status"] == "idle"
        assert call(base, "matchmaking/ticket", token=a)["status"] == "idle"
        call(base, "party/leave", method="POST", token=a)
        assert call(base, "party", token=b)["leader_id"] == friend["user_id"]
        assert call(base, "matchmaking/enqueue", {}, token=a)["status"] == "queued"
        wait_for(lambda: call(base, "matchmaking/ticket", token=b)["status"] == "finished")
        assert call(base, "matchmaking/ticket", token=a)["status"] == "queued"
    call(base, f"rooms/{key}", expected=404)
    call(base, "matchmaking/cancel", method="POST", token=a)
    call(base, "matchmaking/leave", method="POST", token=b)
    call(base, "party/leave", method="POST", token=b)
    call(base, "party/join", invitation, token=c, expected=404)
    result = call(base, f"matches/{key}")
    assert result["mode_id"] == "duo" and len(result["players"]) == 2
    assert {x["team_id"] for x in result["players"]} == {first["team_id"]}
    assert {x["username"] for x in result["players"]} == {"玩家 O'Neil 0", "玩家 O'Neil 1"}
    for sort in ("kills", "wins", "captures", "kd", "headshots", "buildings"):
        top = call(base, f"leaderboard?sort={sort}&limit=1")["players"]
        assert len(top) == 1 and top[0]["rank"] == 1
    assert call(base, "leaderboard")["players"][0]["kills"] == 6
    assert call(base, f"profile/{leader['user_id']}")["career"]["matches"] == 2
    # 改密必须换盐，旧令牌和旧密码也要分别失效。最后用新密码重新登录，确认账号编号没有变化。
    user_id = leader["user_id"]
    old_salt = check_password_hash(read_password_hash(database, user_id), PASSWORD)
    password = {"old_password": PASSWORD, "new_password": "更新密码", "refresh_session": True}
    refreshed = call(base, "auth/password", password, token=a)["session_token"]
    assert check_password_hash(read_password_hash(database, user_id), password["new_password"]) != old_salt
    call(base, "auth/me", token=a, expected=401)
    call(base, "auth/logout", method="POST", token=refreshed)
    call(base, "auth/me", token=refreshed, expected=401)
    login(base, 0, expected=401)
    assert login(base, 0, password["new_password"])["user_id"] == user_id
    print("PASS mode defaults, party teams, leave/requeue, leaderboard, match details, PBKDF2 change and revocation")


if __name__ == "__main__":
    p = argparse.ArgumentParser()
    suffix = ".exe" if os.name == "nt" else ""
    p.add_argument("--server-bin", "--platform-bin", dest="platform_bin", type=Path,
                   default=ROOT / "bin" / ("platform_srv" + suffix))
    p.add_argument("--room-bin", type=Path, default=ROOT / "bin" / ("test_room" + suffix))
    p.add_argument("--real-dedi", type=Path)
    opts = p.parse_args()
    test_platform(opts.platform_bin.resolve(), opts.room_bin.resolve(),
                  opts.real_dedi.resolve() if opts.real_dedi else None)
    test_catalog(opts.platform_bin.resolve(), opts.room_bin.resolve())
    print("test_platform_m1: PASS")
