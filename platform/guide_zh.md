# 从登录到结算，读懂平台服务

平台负责大厅。你通过 HTTP 登录、改配装、邀请好友和排队。开房后，平台发给每位玩家一张票，玩家按票上的地址用 UDP 直连房间。比赛结束时，房间用 HTTP 提交战报，平台写入 SQLite。查历史记录和排行榜时，读的都是这些已保存的结果。

## 第一次运行

Windows 需要 Go 1.23 以上版本和 Python 3，数据库使用系统自带的 `winsqlite3.dll`。在项目根目录打开 PowerShell，运行以下命令。

```powershell
powershell -ExecutionPolicy Bypass -File .\platform\build_release.ps1
```

脚本只编译 `platform/bin/platform_srv_w11.exe` 和 `platform/bin/test_room_w11.exe`，然后运行 Go 测试和 [M1 端到端验收](tests/test_platform_m1.py)。验收在 `platform/tests/` 下创建临时数据库，退出时清理。可选参数 `-RealDedi` 可以指定已有的旧版独服程序，额外检查未上报战报就退出时票据能否正确标为失败。相对路径从 `platform/` 算起。

想单独复查时，在 `platform/` 目录使用 Go 1.23 或更高版本执行以下命令。

```powershell
$env:CGO_ENABLED = '0'
go vet ./...
go test -v -count=1 ./...
New-Item -ItemType Directory -Force bin | Out-Null
go build -trimpath '-ldflags=-s -w' -o bin/platform_srv_w11.exe ./cmd/platform_srv
go build -trimpath '-ldflags=-s -w' -o bin/test_room_w11.exe ./cmd/test_room
python -B tests/test_platform_m1.py --server-bin bin/platform_srv_w11.exe --room-bin bin/test_room_w11.exe
```

验收脚本保留旧参数 `--platform-bin`，它和 `--server-bin` 含义相同。省略两个程序路径时，默认仍使用 `bin/platform_srv.exe` 和 `bin/test_room.exe`。验证本轮改动时请显式传入两个带 `_w11` 的路径。

Linux 还需要支持 JSON 输出的 `sqlite3` 命令行工具（3.33 以上）、`numactl` 和绑定处理器及内存节点的权限。进入 `platform/` 后执行以下命令。

```sh
set -e
export CGO_ENABLED=0
mkdir -p bin
go vet ./...
go test -v -count=1 ./...
go build -trimpath -ldflags="-s -w" -o bin/platform_srv_w11 ./cmd/platform_srv
go build -trimpath -ldflags="-s -w" -o bin/test_room_w11 ./cmd/test_room
python3 -B tests/test_platform_m1.py --server-bin bin/platform_srv_w11 --room-bin bin/test_room_w11
```

## 单人跑完一场模拟比赛

在第一个 PowerShell 窗口从项目根目录启动演示。每次运行都生成新的数据库文件名。这里用了单独的大厅和房间端口。如果已被占用，可以换一组空闲端口，并同步修改第二个窗口的大厅地址。请保留正在运行的旧服务及其数据库。

```powershell
Set-Location platform
$demo = Join-Path .\tests ("demo-w11-" + [guid]::NewGuid().ToString("N") + ".sqlite3")
Write-Output $demo
.\bin\platform_srv_w11.exe --listen 127.0.0.1:19103 --db $demo --port-min 28130 --port-max 28139 --dedi-bin .\bin\test_room_w11.exe
```

在第二个 PowerShell 窗口执行下一段。第一次登录会创建账号，后续请求把登录凭证放在请求头中。这里使用演示密码，只供本机测试。

```powershell
$base = 'http://127.0.0.1:19103/api/v1'
$json = 'application/json'
Invoke-RestMethod "$base/health"
$login = Invoke-RestMethod "$base/auth/login" -Method Post -ContentType $json -Body '{"username":"demo-a","password":"local-demo-a"}'
$headers = @{ Authorization = "Bearer $($login.session_token)" }
(Invoke-RestMethod "$base/catalog/gadgets").gadgets | Select-Object id, name_zh
(Invoke-RestMethod "$base/catalog/perks").perks | Select-Object mask, name_zh
$equipment = '{"primary_weapon_id":0,"gadget_id":1,"perk_flags":5}'
Invoke-RestMethod "$base/loadout" -Method Put -Headers $headers -ContentType $json -Body $equipment
```

内置目录中，武器和道具编号都是 0 到 3。道具依次为医疗包、弹药箱、破片手雷和烟雾弹。技能用二进制位组合，快速换弹占 1，防爆护甲占 2，快速恢复占 4，疾行突击占 8。上面的 `5` 是 `1` 和 `4` 按位或的结果。这四种技能可以组成 0 到 15 的任意数。加载自定义清单后，请按实际编号和掩码选择。更新时要提交整份配装，省略的值会变成 0。如果旧存档有新清单不认识的值，开房时只把本局对应的值改成 0，原存档保留。

下面把最低真人数设为 1，自己就能开房。拿到 `ready` 后立即查询房间，模拟房间默认在验票后等待约 4 秒再提交战报。

```powershell
$policy = '{"min_human_players":1,"fill_bots":1,"mode_id":"conquest_standard"}'
$ticket = Invoke-RestMethod "$base/matchmaking/enqueue" -Method Post -Headers $headers -ContentType $json -Body $policy
$ticket | Select-Object status, match_id, server_port, team_id, squad_id, mode_id
Invoke-RestMethod "$base/rooms/$($ticket.match_id)"
```

稍后查询票据。看到 `finished` 说明战报已保存，房间也正常退出了。此时房间详情会返回 404，仍能用同一个编号查到战报。

```powershell
Invoke-RestMethod "$base/matchmaking/ticket" -Headers $headers | Select-Object status, match_id
(Invoke-RestMethod "$base/profile/history?limit=1" -Headers $headers).matches
(Invoke-RestMethod "$base/matches/$($ticket.match_id)").players
(Invoke-RestMethod "$base/leaderboard?sort=kd&limit=20").players
```

## 邀请好友一起排队

继续用第二个窗口，等上一局结束后再运行。这里用两个账号模拟两位玩家。第一个账号创建派对，把返回的 `party_id` 私下分享给第二个人。每位成员都要用自己的登录凭证提交相同的匹配条件。下面的两个请求把最低真人数都设成 2。

```powershell
$friend = Invoke-RestMethod "$base/auth/login" -Method Post -ContentType $json -Body '{"username":"demo-b","password":"local-demo-b"}'
$friendHeaders = @{ Authorization = "Bearer $($friend.session_token)" }
$party = Invoke-RestMethod "$base/party/create" -Method Post -Headers $headers
$invite = @{ party_id = $party.party_id } | ConvertTo-Json
Invoke-RestMethod "$base/party/join" -Method Post -Headers $friendHeaders -ContentType $json -Body $invite
$duo = '{"min_human_players":2,"mode_id":"conquest_standard"}'
Invoke-RestMethod "$base/matchmaking/enqueue" -Method Post -Headers $headers -ContentType $json -Body $duo | Select-Object status
$second = Invoke-RestMethod "$base/matchmaking/enqueue" -Method Post -Headers $friendHeaders -ContentType $json -Body $duo
$first = Invoke-RestMethod "$base/matchmaking/ticket" -Headers $headers
$first, $second | Select-Object match_id, team_id, squad_id, slot_id
```

在这个独立演示里，第一人先看到 `queued`，第二人入队后开房。对照两行输出，双方的比赛编号、阵营号和小队号相同，各自的槽号不同。

- 派对人数由模式的 `squad_size` 决定，默认 4 人。队长退出后，最早加入的其余成员接任，最后一人退出时派对解散。
- 大厅自动用邀请码为成员分组，入队时可省略 `squad_id`。正式派对可以与散人和其他派对共用队列。达到人数门槛就开房，只有进入同一批次的队友才能一起分队，创建派对不会代替成员入队或预留空位。
- 旧客户端不建派对，直接手填字符串 `squad_id` 时，沿用独立的私人队列。队名最多 128 个 UTF-8 字节。超过模式小队上限的队伍会分成多个小队。票上的 `squad_id` 是房间内的数字编号，邀请码只在大厅使用。
- `min_human_players` 允许 1 到 64，省略或填 0 时采用 64。`fill_bots` 默认 0，不能为负，两者之和最多 64。省略地图时用默认图，省略模式时先取地图的 `default_mode`，再取目录默认模式。内置模式是 `conquest_standard`。
- 排队中、已就绪或已上报时，重复提交同一策略可取回原票。改地图、模式、人数、机器人数量或小队会收到 409。排队中用 `cancel`，已经开房用 `leave`。后者会放弃本人票据、使平台上未兑换的旧令牌失效，原房间仍可上报。旧房间收尾时不会覆盖新票。比赛结束或失败后可以直接重新排队。

结束演示时，在第一个窗口按 **Ctrl+C**。平台先停止接收新连接，等待正在处理的 HTTP 请求，最多 15 秒，然后回收房间并关闭数据库。重启后会话、队列和派对清空。想再查看这次演示的账号与战绩，可重新启动演示程序，给 `--db` 传入第一步打印的文件名并重新登录。

## 30 条 HTTP 接口速查

所有路径都以 `/api/v1` 开头。正文最多 1 MiB，一次提交一个 JSON 值。下表的“公开”表示无需登录，“玩家”需要登录凭证，“房间”需要平台发给房间的专属结算凭证。

| 调用者 | 方法和路径 | 参数与结果 |
|---|---|---|
| 公开 | `GET /health` | 正常时返回 `{"status":"ok"}`。 |
| 公开 | `GET /metrics` | 当前大厅的请求、会话、房间和 Go 运行时统计。 |
| 公开 | `GET /catalog/weapons` | 武器清单 `weapons` 和校验值 `crc64`。 |
| 公开 | `GET /catalog/maps` | `maps` 和 `default_map_id`，每张地图有自己的默认模式。 |
| 公开 | `GET /catalog/modes` | `modes` 和 `default_mode_id`。旧目录的列表可以为空，仍支持标准征服。 |
| 公开 | `GET /catalog/factions` | 阵营清单 `factions`，含颜色和小队呼号。 |
| 公开 | `GET /catalog/gadgets` | 道具清单 `gadgets`，含编号、名称和简介。 |
| 公开 | `GET /catalog/perks` | 技能清单 `perks`，含位号 `bit` 和掩码 `mask`。 |
| 公开 | `POST /auth/login` | 提交 `username` 和 `password`，返回 `user_id`、`session_token` 和 `loadout`。 |
| 玩家 | `GET /auth/me` | 本人的账号编号、用户名、创建时间、配装和派对。 |
| 玩家 | `POST /auth/logout` | 立即吊销当前令牌，返回 `logged_out`。 |
| 玩家 | `POST /auth/password` | 提交 `old_password` 和 `new_password`。可选 `refresh_session` 决定是否换发令牌。 |
| 玩家 | `GET /loadout` | 返回 `primary_weapon_id`、`gadget_id`、`perk_flags` 和 `updated_at`。 |
| 玩家 | `PUT /loadout` | 提交前三个字段，校验成功后保存并返回新配装。 |
| 玩家 | `POST /party/create` | 可选 `mode_id`，返回 `party_id`、`leader_id`、`members`、`mode_id` 和 `squad_size`。 |
| 玩家 | `POST /party/join` | 用 `party_id` 加入派对，重复加入同一派对不重复占位。 |
| 玩家 | `GET /party` | 查看派对，`members` 为账号编号列表。没有派对时邀请码为空、成员为 `[]`。 |
| 玩家 | `POST /party/leave` | 退出派对并撤销本人仍在等待的匹配，已经开房的名单保持不变。 |
| 公开 | `GET /rooms` | `queued_players` 为排队总人数，`active_rooms` 为按端口排序的活跃房间。 |
| 公开 | `GET /rooms/{match_id}` | 查询单个活跃房间。启动中、已结束或不存在的房间返回 404。 |
| 玩家 | `POST /matchmaking/enqueue` | 可传 `map_id`、`mode_id`、`min_human_players`、`fill_bots`、`squad_id`。 |
| 玩家 | `GET /matchmaking/ticket` | 查询当前票据。无票时状态为 `idle`。 |
| 玩家 | `POST /matchmaking/cancel` | 排队时取消并返回 `cancelled`，否则返回 `idle`，保留已有的就绪票。支持分块传输的空正文。 |
| 玩家 | `POST /matchmaking/leave` | 放弃 `ready`、`reported`、`finished` 或 `failed` 票据，恢复 `idle`。排队中调用返回 409。 |
| 房间 | `POST /matchmaking/redeem` | 用 `match_id` 和 `connect_token` 兑换一次入场资格，成功时返回该玩家的名单记录。 |
| 房间 | `POST /match/report` | 提交战报，保存成功后返回 `accepted` 和 `match_id`。 |
| 玩家 | `GET /profile/history` | 本人账号、`career` 生涯汇总和 `matches` 近期战绩。 |
| 公开 | `GET /profile/{user_id}` | 查看指定玩家的生涯汇总和近期战绩。 |
| 公开 | `GET /leaderboard` | 按 `sort` 排序，返回 `sort`、`limit` 和 `players`。 |
| 公开 | `GET /matches/{match_id}` | 查看已保存的对局信息和所有真人战绩，`players` 按槽号排序，含用户名和队号。 |

## 查看大厅状态

演示服务启动后，在另一个 PowerShell 窗口运行以下命令。这个接口无需登录，对外部署时请限制能访问它的网络范围。

```powershell
Invoke-RestMethod http://127.0.0.1:19103/api/v1/metrics
```

| 字段 | 如何理解 |
|---|---|
| `uptime_sec` | 当前大厅已运行的整秒数。重启后所有累计值都从零开始。 |
| `requests_total`、`requests_in_flight` | 累计收到的请求数、尚未处理完的请求数。两者都包含正在查看指标的这次请求。 |
| `rate_limited_total`、`active_sessions` | 登录和入队被限流的总次数、当前有效的登录令牌数。同一账号可有多个令牌。 |
| `queued_players`、`active_rooms` | 等待凑人的玩家数、已经就绪且还没退出的房间数。已上报但还没退出的房间仍算活跃。 |
| `matches_started`、`matches_finished`、`matches_failed` | 房间就绪算开局。战报保存成功且房间正常退出才算完成。启动失败、崩退或缺战报都算失败。启动失败不增加开局数。 |
| `goroutines`、`heap_alloc_mb` | Go 正在管理的轻量任务数，以及堆上对象占用的内存，单位为 MiB。 |

每次响应都带有请求编号 `X-Request-Id` 和 `X-Content-Type-Options: nosniff`。超过 200 毫秒的请求会记录编号、路由模板、状态码和用时。处理函数发生 panic 时，平台丢弃未发送的正文，向调用者返回统一的 JSON 500，在服务端记录调用栈。排查时用编号查日志，无需转发玩家的令牌。

客户端可发送 `Accept-Encoding: gzip`。正文达到 512 字节时平台会压缩，小响应仍发原文。清单在启动时就准备好原文和压缩版。浏览器跨域调试默认关闭，可在演示启动命令后追加 `--cors-origin http://localhost:5173`，将地址换成调试页面的协议、主机和端口，末尾不加斜线。跨域预检通过后仍要按接口要求登录。

HTTP 请求头上限为 1 MiB，读请求头、读完整请求、写响应和空闲连接的超时分别为 5、15、30 和 60 秒。按 Ctrl+C 后先停止接收新连接，给正在处理的战报等请求最多 15 秒收尾，接着回收房间，最后关闭数据库。

## 凭证、错误和统计

玩家优先使用 `Authorization: Bearer <session_token>`，也支持 `X-Session-Token`。玩家写请求兼容在 JSON 里提供 `session_token`。部分旧接口还接受网址中的同名参数，建议用请求头，防止令牌出现在访问记录里。登录凭证有效期为 24 小时。改密需要验证旧密码，成功后其他会话失效，当前会话默认保留。若设置 `refresh_session: true`，需改用返回的新令牌。公开资料和战报不返回密码摘要、会话令牌、个人配装或派对邀请码。

建号和改密时，平台为每次操作生成 16 字节随机盐，使用 PBKDF2-HMAC-SHA256 计算 100,000 轮，将 32 字节摘要保存为 `pbkdf2_sha256$100000$<salt_hex>$<hash_hex>`。即使两人的密码相同，盐也会不同。旧账号仍用原密码登录，验证成功后才自动升级旧版单轮 SHA-256 摘要。输错密码不改记录。升级写回时会核对旧摘要，避免覆盖别人刚刚完成的改密。密码计算期间不占用 SQLite 的锁。

登录和入队按实际连接 IP 分别限流，每个桶最多有 120 次请求额度，每秒恢复 2 次。平台忽略客户端提供的转发地址。遇到 429 时按 `Retry-After: 1` 等待后重试。400 先查 JSON 和参数，401 查凭证，404 查资源是否存在，409 查队列状态、派对人数或重复操作，503 查端口、独服路径和启动日志。默认使用本机 HTTP。对外部署前应配置 TLS 和访问控制。

两种资料接口和排行榜都支持 `limit`，默认 20，输入整数会限制到 1 至 100。个人资料按结束时间从新到旧排列，`limit` 只影响明细，不影响生涯总计。排行榜只统计有战绩的账号，可按 `kills`（默认）、`wins`、`captures`、`kd`、`headshots` 或 `buildings` 降序排列，同分时账号编号小的在前。每行含 `rank`、`user_id`、`username`、`matches`、`wins`、`kills`、`deaths`、`headshots`、`captures`、`buildings_broken` 和 `kd`。击杀死亡比用总击杀数除以总死亡数，零死亡时除以 1。

## 如何替换依赖和验证性能

在 [HTTP 服务接口](internal/api/deps.go) 中，`api.NewWithServices` 接收账号存储 `AccountStore`、匹配服务 `MatchService` 和目录读取接口 `CatalogReader`。好友组队的 `PartyService` 由匹配服务一并实现。需要开启跨域调试时使用 `api.NewWithOptions`。

在 [匹配接口](internal/matchmaker/deps.go) 中，`matchmaker.NewWithDeps` 接收读配装和写战报的 `Store`，以及探测端口和启动房间的 `RoomLauncher`。它返回的 `RoomHandle` 提供进程信息、等待退出和停止房间的操作。原有 `New` 和 `NewWithCatalog` 仍连接真实服务。测试时可传入内存里的替身，模拟开房失败或崩退，无需创建数据库或占用 UDP 端口。

SQLite 开启 WAL，写入先进入预写日志。连接使用 `synchronous=NORMAL`、16 MiB 页缓存目标、内存临时表和 5 秒锁等待上限。启动时自动补齐结束时间、对局与槽号、玩家与击杀数这三组索引。数据库测试用 `EXPLAIN QUERY PLAN` 检查查询计划，并在临时库里并发读写。在 `platform/` 下运行以下命令，可以查看生涯、排行榜和战报写入的耗时与内存分配。

```powershell
go test -run '^$' -bench 'Benchmark(StatsParallel|SaveReport)' -benchmem ./internal/db
```

## 对照代码排查一次开房

1. [启动配置](cmd/platform_srv/main.go) 中，`--listen` 默认监听 `127.0.0.1:18080`。`--server-ip` 控制票据上的房间 IPv4 地址，默认 `127.0.0.1`。`--port-min` 到 `--port-max` 默认是 27100 到 27199，包含两端。`--db-path` 和 `--db` 等效。请显式指定演示库，避免打开默认的 `platform.sqlite3`。
2. [内容目录](internal/catalog/load.go) 在启动时读取。默认独服会尝试只读加载 `cooked_sim_data/`。只指定 `--dedi-bin` 时沿用内置目录，发现已有地图清单时会打印提示。需要新目录时显式传 `--content-dir`，其中至少要有 `weapons_catalog.json` 和 `maps_manifest.json`。模式、阵营、道具、技能清单可以缺省，已有文件损坏会报错。`--map-name` 和 `--map-crc64` 可设置默认地图与预期校验值。目录选图时优先采用可用的旧版地图和对应校验值，`--force-map-v2` 可强制使用新版。
3. [房间启动器](internal/spawner/spawner.go) 把名单写入 `BF_ROSTER_JSON`，下发 `BF_MODE_ID`、`BF_RESPAWN_TICKS`、`BF_REDEPLOY_TICKS`、`BF_BLEED_INTERVAL`、`BF_FRIENDLY_FIRE` 和 `BF_SQUAD_SIZE`。默认用模式的 `starting_tickets` 设置 `--tickets`。要手动覆盖，可以写 `--dedi-arg=--tickets --dedi-arg=300`。每个参数独立传递。
4. 房间先绑定 UDP 端口再打印就绪信息。平台核对端口和地图校验值，`--startup-timeout` 默认 10 秒。Windows 用作业对象跟踪房间并校验处理器绑定，Linux 用 `numactl` 绑定处理器与内存节点，并设置父进程退出信号。平台异常退出时，操作系统会清理房间。启动失败或异常退出时，平台日志最多保留最后 20 行房间输出，已知的结算令牌和入场令牌会被遮盖。
5. [匹配管理器](internal/matchmaker/matchmaker.go) 发放私有票据。公开房间显示 `match_id`、`server_ip`、`port`、`humans`、`bots`、`max_players`、`map_name`、`mode_id`、`map_crc64`、`started_at` 和 `status`。票据用 `server_port` 和 `map_id`，另有本人槽号、队号、小队号、配装及一次性的 `connect_token`。再次查票只取回原票。
6. [模拟房间](cmd/test_room/main.go) 用 `Authorization: Bearer <report_token>` 调用验票和战报接口，也可在 JSON 里传 `report_token`。战报包含 `match_id`、`map_name`、`map_crc64`、`winner_team`、`duration_ticks` 和 `player_match_stats`（兼容 `players`）。每名真人必须恰好出现一次，机器人不入库。省略 `mode_id` 或 `team_id` 时由平台补齐，显式填写则须与开局一致。胜方 0、1 对应两队，2 或 255 表示平局，双方都不计胜。重复验票和重复提交战报都会被拒绝。
7. [数据库](internal/db/db.go) 在同一个事务里保存整场和每名玩家的数据，任意一行失败都会回滚。成功后票据变为 `reported`，正常退出后变为 `finished`，异常退出或缺少战报会变为 `failed`。进程退出后回收端口和入场令牌，内存只保留最近 1,024 个结束房间的凭据和 4,096 张终态票。旧库打开时自动补齐 `match_history.mode_id` 和 `player_match_stats.team_id`。旧记录的模式默认为 `conquest_standard`，没有队号时按 `slot_id % 2` 计算。旧配装表限制只能选四把武器的约束也会自动迁移。

更完整的环境变量清单和战报 JSON 示例见 [README](README.md)，全部路由注册在 [api.go](internal/api/api.go)。
