# Module 1 — platform_srv

The lobby handles accounts, loadouts, parties, matchmaking, room processes
and results over HTTP. Once players have a ticket, they connect directly to the
room over UDP. The [Chinese walkthrough](guide_zh.md) shows how to run a
simulated match and join a two-player party.

## Build and verify in isolation

Use Go 1.23+ with `CGO_ENABLED=0` and Python 3. The Go module uses the standard
library. Windows amd64 uses `winsqlite3.dll`. Linux requires the `sqlite3` CLI
with JSON output (3.33+), `numactl` and permission to bind CPU and memory nodes.

From the repository root on Windows, run the staged release script.

```powershell
powershell -ExecutionPolicy Bypass -File .\platform\build_release.ps1
```

The script builds only `platform/bin/platform_srv_w11.exe` and
`platform/bin/test_room_w11.exe`, runs the Go suite and runs the M1 Python
acceptance tests on temporary databases under `platform/tests/`. The optional
`-RealDedi` argument runs an additional smoke test for a legacy executable
that exits without reporting results. Relative paths resolve from `platform/`.

For individual checks, run these commands **inside `platform/`** with a Go
1.23+ toolchain on the path.

```powershell
$env:CGO_ENABLED = '0'
if (Select-String -Path internal\catalog\*.go -Pattern 'platform_srv/internal/spawner' -Quiet) { throw 'catalog imports spawner' }
go vet ./...
go test -v -count=1 ./...
New-Item -ItemType Directory -Force bin | Out-Null
go build -trimpath '-ldflags=-s -w' -o bin/platform_srv_w11.exe ./cmd/platform_srv
go build -trimpath '-ldflags=-s -w' -o bin/test_room_w11.exe ./cmd/test_room
python -B tests/test_platform_m1.py --server-bin bin/platform_srv_w11.exe --room-bin bin/test_room_w11.exe
```

On Linux, run the equivalent checks inside `platform/`.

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

Pass both binary paths for staged tests. Python still accepts `--platform-bin`
as an alias for `--server-bin`, and defaults to the legacy names
`bin/platform_srv` and `bin/test_room` with the OS-specific extension.

## Run an isolated demo

In a PowerShell window inside `platform/`, use a fresh filename and separate
ports. If these ports are occupied, choose free ones and adjust the client URL.
Keep the running service and its database untouched.

```powershell
$demo = Join-Path .\tests ("demo-w11-" + [guid]::NewGuid().ToString("N") + ".sqlite3")
.\bin\platform_srv_w11.exe --listen 127.0.0.1:19103 --db $demo --port-min 28130 --port-max 28139 --dedi-bin .\bin\test_room_w11.exe
```

In another window, check `http://127.0.0.1:19103/api/v1/health`. Use Ctrl+C in
the demo window to shut down that instance. The service allows up to 15 seconds
for HTTP requests to finish, then reaps rooms and closes SQLite.

### Startup options and content

| Option | Behavior |
|---|---|
| `--listen` | HTTP bind address, default `127.0.0.1:18080`. |
| `--cors-origin` | Optional single browser origin, e.g. `http://localhost:5173`. Omit the trailing slash. Cross-origin access is disabled by default. |
| `--db` or `--db-path` | SQLite file. The default is `platform.sqlite3` in the working directory. Always pass a separate demo path. |
| `--port-min`, `--port-max` | Inclusive UDP pool, default 27100–27199. |
| `--server-ip` | Room IPv4 address on tickets, default `127.0.0.1`. |
| `--startup-timeout` | Deadline for the readiness banner, default `10s`. |
| `--dedi-bin` | Use this room executable. By itself this keeps the built-in catalog and logs a hint if a repository manifest exists. |
| `--content-dir` | Explicit catalog directory. Errors stop startup before the database opens. With neither this flag nor `--dedi-bin`, the lobby first tries the repository's `cooked_sim_data/` read-only, then falls back to built-ins. |
| `--map-name`, `--map-crc64` | Override the default map name and optional expected hexadecimal CRC. A selected catalog asset supplies its own path and CRC together. |
| `--force-map-v2` | Choose v2 even if the map's legacy v1 file is available. |
| `--dedi-arg=VALUE` | Repeat once per argument, e.g. `--dedi-arg=--tickets --dedi-arg=300`. Legacy manually selected maps remain usable. |

An explicit catalog needs `weapons_catalog.json` and `maps_manifest.json`.
The optional files are `modes_catalog.json`, `factions_catalog.json`,
`gadgets_catalog.json` and `perks_catalog.json`. Missing optional files use
legacy defaults. Present files must validate. The catalog rejects duplicate
identifiers, invalid default modes, unmatched legacy path/CRC pairs, invalid
mode settings and out-of-range RGB components. Old catalogs can return an
empty `modes` array while still supporting `conquest_standard`.

## All 30 HTTP routes

Prefix every path with `/api/v1`. Send one JSON value per body, up to 1 MiB.
Use `Authorization: Bearer <session_token>` for **player** requests.
`X-Session-Token` is also supported. Player writes accept a JSON
`session_token`. Legacy player reads, loadout updates and enqueue also accept a
query token. Prefer headers to keep tokens out of URL logs. **Room** requests
use a separate `Authorization: Bearer <report_token>` or JSON `report_token`.

| Method and path | Access | Input or result |
|---|---|---|
| `GET /health` | Public | `{"status":"ok"}`. |
| `GET /metrics` | Public | Live HTTP, session, matchmaking and Go runtime counters. |
| `GET /catalog/weapons` | Public | `format`, `crc64` and `weapons`. |
| `GET /catalog/maps` | Public | `format`, `default_map_id` and `maps`, including each `default_mode`. |
| `GET /catalog/modes` | Public | `format`, `default_mode_id` and `modes`. |
| `GET /catalog/factions` | Public | `format` and `factions`. |
| `GET /catalog/gadgets` | Public | `GADGETS_CATALOG v1` and `gadgets` by ID. |
| `GET /catalog/perks` | Public | `PERKS_CATALOG v1` and `perks` with `bit` and `mask`. |
| `POST /auth/login` | Public | `username` and `password` register on first use. Returns `user_id`, `session_token` and `loadout`. |
| `GET /auth/me` | Player | `user_id`, `username`, `created_at`, `loadout` and `party`. |
| `POST /auth/logout` | Player | Revokes this session immediately and returns `logged_out`. |
| `POST /auth/password` | Player | `old_password`, `new_password` and optional `refresh_session`. Returns `updated` and a replacement token if requested. |
| `GET /loadout` | Player | `primary_weapon_id`, `gadget_id`, `perk_flags` and `updated_at`. |
| `PUT /loadout` | Player | Replaces all three equipment values. Omitted values become zero. |
| `POST /party/create` | Player | Optional `mode_id`. Returns `party_id`, `leader_id`, `members` (user IDs), `mode_id` and `squad_size`. |
| `POST /party/join` | Player | Invite code `party_id`. Joining the same party again returns its current membership. |
| `GET /party` | Player | Current party. An ungrouped user has an empty `party_id` and `members: []`. |
| `POST /party/leave` | Player | Returns `left`. Cancels this member's waiting request. Leadership passes to the next member. Empty parties dissolve. |
| `GET /rooms` | Public | `queued_players` and `active_rooms` ordered by port. |
| `GET /rooms/{match_id}` | Public | One active room. Starting or closed rooms return 404. |
| `POST /matchmaking/enqueue` | Player | Optional `map_id`, `mode_id`, `min_human_players`, `fill_bots` and string `squad_id`. Returns the current ticket. |
| `GET /matchmaking/ticket` | Player | Read the current ticket, including the original connection details while ready. |
| `POST /matchmaking/cancel` | Player | Removes a waiting player and returns `cancelled`. Otherwise returns `idle` without clearing a ready ticket. Empty chunked bodies work. |
| `POST /matchmaking/leave` | Player | Clears a non-queued ticket, invalidates any unused platform redemption and returns `idle`. Use cancel while queued. |
| `POST /matchmaking/redeem` | Room | `match_id` and one-use `connect_token` return that player's roster entry. |
| `POST /match/report` | Room | Commits one validated result and returns `accepted` with `match_id`. |
| `GET /profile/history` | Player | Own `user_id`, `username`, lifetime `career` and recent `matches`. |
| `GET /profile/{user_id}` | Public | Same career and recent match fields for any existing account. |
| `GET /leaderboard` | Public | `sort`, `limit` and ranked `players`. |
| `GET /matches/{match_id}` | Public | Saved match metadata and a `players` array with each human's username, team and stats, ordered by slot. |

### Monitoring and HTTP behavior

Read `GET /api/v1/metrics` without a token. For the isolated demo, run
`Invoke-RestMethod http://127.0.0.1:19103/api/v1/metrics`. The numbers
describe this lobby instance and reset on restart. Limit access to the route
at the network boundary when exposing the service.

| Fields | Meaning |
|---|---|
| `uptime_sec`, `requests_total`, `requests_in_flight` | Whole seconds since startup, requests received and requests still running. Both request counts include this poll. |
| `rate_limited_total`, `active_sessions` | Requests rejected by either rate limiter and valid session tokens. One account can hold several tokens. |
| `queued_players`, `active_rooms` | Players waiting for a batch and rooms from readiness through process exit, including reported rooms. |
| `matches_started`, `matches_finished`, `matches_failed` | Rooms that reached readiness, saved a report and exited cleanly, or failed to launch or finish. A launch failure can increase failures without increasing starts. |
| `goroutines`, `heap_alloc_mb` | Current Go goroutine count and memory allocated to Go heap objects in MiB. |

Each response includes `X-Request-Id` and `X-Content-Type-Options: nosniff`.
Requests taking over 200 ms produce a structured warning with the ID, route,
status and duration. A handler panic discards partial output, logs the stack
and returns a generic JSON 500. Trace logs omit query strings and bodies.
Clients accepting gzip receive compressed JSON at 512 bytes or more.
The lobby prepares both versions of large catalogs once at startup.
Header reads, full reads, writes and idle connections have limits of
5, 15, 30 and 60 seconds respectively. Request headers are limited to 1 MiB.

### Accounts and loadouts

Sessions last 24 hours. Changing a password revokes other sessions. With
`refresh_session: true` the caller's session is replaced too. A restart clears
sessions, parties and queues. SQLite retains accounts, loadouts and results.
Registration and password changes use PBKDF2-HMAC-SHA256 with 100,000
iterations, a fresh 16-byte random salt and a 32-byte result. The stored
format is `pbkdf2_sha256$100000$<salt_hex>$<hash_hex>`. Successful login
upgrades a legacy salted SHA-256 record automatically. A wrong password
leaves it unchanged. The conditional update protects concurrent password
changes. Derivation runs outside SQLite locks. Use TLS and access controls
when deploying beyond a trusted local environment.

Login and enqueue each have an independent bucket per connecting IP. Each can
burst to 120 requests and refills at two requests per second. Forwarded IP
headers are ignored. A 429 response includes `Retry-After: 1`. Other common
errors are 400 for bad input, 401 for invalid credentials, 404 for an unknown
resource, 409 for a state conflict and 503 for room startup failure.

The built-in weapon and gadget IDs each range from 0 to 3. Gadgets in order are
`medkit`, `ammo_crate`, `frag_grenade` and `smoke_grenade`. Combine perk masks
with bitwise OR. The defaults are `fast_reload` (1), `flak_armor` (2),
`quick_regen` (4) and `sprint_boost` (8), so 0–15 are valid. Custom catalogs
control the allowed IDs and bits. A saved value missing from a later catalog
falls back to zero for the room only.

### Matching and tickets

The minimum human count defaults to 64 (also for zero). It must be 1–64 after
defaulting. `fill_bots` defaults to zero and cannot exceed the remaining slots.
The mode defaults to the selected map's `default_mode`, then the catalog default,
with `conquest_standard` built in. Unknown map or mode IDs return 400.

Every party member enqueues separately with the same policy. The server
automatically uses the invite code to group members. They share a queue with
other players, so only members in the same launch batch can be grouped. Match
the human threshold to the intended group size when testing together. The mode
sets the party capacity (four by default). A manual `squad_id` without a party
is a legacy private queue key of up to 128 UTF-8 bytes. Groups larger than the
mode limit are split into squads. Each squad gets a numeric `team_id` and
`squad_id` in the room. The invitation stays in the lobby.

Repeating the same request in `queued`, `ready` or `reported` returns the
current ticket. Changing its policy returns 409. Players can queue again after
`finished` or `failed`. Leaving a match clears only that player's local ticket.
The room can still report the original roster. A late report cannot overwrite
a newer ticket.

Room summaries contain `match_id`, `server_ip`, `port`, `humans`, `bots`,
`max_players`, `map_name`, `mode_id`, `map_crc64`, `started_at` (Unix seconds)
and `status` (`ready` or `reported`). A ready ticket uses `server_port` and
`map_id`, plus `slot_id`, `team_id`, numeric `squad_id`, `assigned_weapon`,
`gadget_id`, `perk_flags`, `process_id`, `numa_node` and a private 16-digit
hexadecimal `connect_token`. Reading a ticket never creates a new token.

## Dedicated room contract

The child receives `--port`, `--bots` and, on loopback, `--loopback-only`.
The platform supplies `--tickets` from `starting_tickets` unless overridden
by `--tickets N` or `--tickets=N`. It selects the map with `--map` when a
catalog path is available. Private environment variables carry the rest.

| Purpose | Variables |
|---|---|
| Room identity and callback | `BF_MATCH_ID`, `BF_REPORT_URL`, `BF_REPORT_TOKEN` |
| Content and endpoint | `BF_MAP_NAME`, `BF_MAP_CRC64`, `BF_SERVER_PORT`, optional `BF_WEAPONS_PATH` |
| Mode | `BF_MODE_ID`, `BF_RESPAWN_TICKS`, `BF_REDEPLOY_TICKS`, `BF_BLEED_INTERVAL`, `BF_FRIENDLY_FIRE` (0 or 1), `BF_SQUAD_SIZE` |
| Human roster | `BF_ROSTER_JSON` contains `user_id`, `slot_id`, `connect_token`, `assigned_weapon`, `team_id`, `squad_id`, `gadget_id` and `perk_flags` per player. |

Bind the assigned UDP port before printing
`Listening on UDP <port> | ... | MapCRC64=<hex>`. The lobby checks the port
and expected CRC before issuing tickets. Windows assigns the suspended child
to a kill-on-close Job Object and verifies its CPU affinity before resuming.
Linux uses NUMA CPU and memory binding plus `Pdeathsig`. Startup and abnormal
exit diagnostics include up to 20 recent output lines with known room and
connection tokens redacted. Clients receive short errors.

After admitting players, post the result to `BF_REPORT_URL` with the room
credential. A one-human draw could look like this.

```json
{
  "match_id": "<BF_MATCH_ID>",
  "map_name": "rotterdam_greybox",
  "map_crc64": "0123456789abcdef",
  "mode_id": "conquest_standard",
  "winner_team": 255,
  "duration_ticks": 7200,
  "player_match_stats": [
    {"user_id": 1, "slot_id": 0, "team_id": 0, "kills": 3, "deaths": 2,
     "headshots": 1, "captures": 4, "buildings_broken": 5}
  ]
}
```

Include each human exactly once and omit bots. `players` is a legacy alias.
Map and CRC must match. Omitted mode and team are filled from the roster and
room configuration. Explicit mismatches are rejected. Counters and duration
must be nonnegative and headshots cannot exceed kills. Teams 0 and 1 can win.
Values 2 and 255 both mean a draw. Duplicate redemptions and reports are
rejected. Match metadata and player rows commit together. The ticket becomes
`reported` after commit, then `finished` on normal process exit. Crashes or
a missing report yield `failed`. The lobby releases ports and active tokens,
retains up to 1,024 closed-room credentials and up to 4,096 terminal tickets.

## Service boundaries and SQLite performance

[HTTP handlers](internal/api/deps.go) accept an `AccountStore`, a
`MatchService` including `PartyService`, and a `CatalogReader` through
`api.NewWithServices`. Use `api.NewWithOptions` for a trusted CORS origin.
[Matchmaking](internal/matchmaker/deps.go) accepts a `Store` and
`RoomLauncher` through `matchmaker.NewWithDeps`. The launcher returns a
`RoomHandle` for metadata, waiting and shutdown. The original `New` and
`NewWithCatalog` constructors still wire up SQLite and the process launcher.
In-memory tests can drive these paths without binding UDP ports.

SQLite uses WAL, `synchronous=NORMAL`, a 16 MiB cache target per connection,
memory-backed temporary tables and a 5-second busy timeout. Startup adds
indexes on match finish time, match and slot, and player and kills. The
database tests inspect query plans and exercise concurrent reads and writes.
To measure profile, leaderboard and report performance on temporary data,
run `go test -run '^$' -bench 'Benchmark(StatsParallel|SaveReport)' -benchmem ./internal/db`.

## History and rankings

Opening an older database automatically adds missing `match_history.mode_id`
(default `conquest_standard`) and `player_match_stats.team_id`. Old entries
without a team use `slot_id % 2`. The migration also removes the obsolete
four-weapon limit on older loadout tables.

Profiles and rankings accept `limit`, default 20, clamped to 1–100. A profile's
limit affects only its newest-first matches. Lifetime totals include `matches`,
`wins`, `kills`, `deaths`, `headshots`, `captures` and `buildings_broken`.
`GET /api/v1/leaderboard?sort=kd&limit=20` ranks players with saved matches.
Allowed sorts are `kills` (default), `wins`, `captures`, `kd`, `headshots`
and `buildings`. Each row adds `rank`, `user_id`, `username` and
`kd = kills / max(1, deaths)` to those totals. Ties use ascending user ID.
Public results exclude session tokens, hashes, invite codes and loadouts.
