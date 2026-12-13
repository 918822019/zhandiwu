// ============================================================================
// 文件导读：多人联机独立服务器主程序（bf_dedi_svr.exe）
// ----------------------------------------------------------------------------
// 小白理解：每场联机对局由 Go 平台启动一个本进程（也可手动命令行启动直连测试）。
//   它加载地图/动作/武器包，绑定 UDP 端口，以 60 Hz 固定节拍驱动 GameAuthority
//   收集所有玩家输入、推进权威模拟并广播增量快照，对局结束后把战报 HTTP 发回大厅。
// ============================================================================
#include "game_authority.hpp"
#include "native_udp_backend.hpp"
#include "dedi_tick_scheduler.hpp"
#include "room_control.hpp"
#include "sim/weapon_catalog.hpp"
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
// 独服先处理装备路径和自动端口，再把其余选项交给共享解析器统一校验。
bool ParseOptions(int argc, char** argv, bf::net::DediServerOptions& options, std::string_view& weapons) {
    // 只有命令行没写的项目才查环境变量。这样即使环境里的旧值无效，也能用命令行纠正。
    struct Fallback { const char* option; const char* env; bool present = false; };
    Fallback defaults[] = {
        {"--mode", "BF_MODE_ID"}, {"--respawn-ticks", "BF_RESPAWN_TICKS"},
        {"--redeploy-ticks", "BF_REDEPLOY_TICKS"}, {"--bleed-interval", "BF_BLEED_INTERVAL"},
        {"--friendly-fire", "BF_FRIENDLY_FIRE"}, {"--squad-size", "BF_SQUAD_SIZE"},
        {"--idle-timeout-sec", "BF_IDLE_TIMEOUT_SEC"}
    };
    std::vector<const char*> args{argv[0]};
    bool auto_port = false;
    for (int i = 1; i < argc; ++i) {
        const int first = i;
        const std::string_view arg = argv[i];
        if (arg == "--loopback-only") {
            args.push_back(argv[i]);
            continue;
        }
        // 先配对选项和值，防止取走 --weapons 后，前面漏写值的选项误用后面的参数。
        const auto equals = arg.find('=');
        const auto name = arg.substr(0, equals);
        std::string_view value;
        if (equals != arg.npos) {
            value = arg.substr(equals + 1);
        } else {
            if (++i >= argc || std::string_view(argv[i]).starts_with("--")) return false;
            value = argv[i];
        }
        if (value.empty()) return false;
        if (name == "--weapons") {
            weapons = value;
            continue;
        }
        if (name == "--port") {
            auto_port = value == "0";
            if (auto_port) continue;
        }
        for (auto& item : defaults) if (name == item.option) item.present = true;
        args.insert(args.end(), argv + first, argv + i + 1);
    }
    for (const auto& item : defaults) {
        if (item.present) continue;
        if (const auto* value = std::getenv(item.env); value && *value) {
            args.push_back(item.option);
            args.push_back(value);
        }
    }
    if (bf::net::ParseDediServerOptions(int(args.size()), args.data(), options).error != bf::net::DediOptionError::None)
        return false;
    // 绑定端口 0 时由系统挑选空闲端口，启动日志会输出实际端口号。
    if (auto_port) options.port = 0;
    return true;
}

// 名单中省略阵营或小队时，交给原来的分组规则决定。先验证完整数字，防止把 256 截短成 0。
std::optional<std::uint8_t> RosterValue(std::string_view member, std::string_view key, unsigned limit) {
    if (member.find(room::Quote(key)) == member.npos) return std::nullopt;
    const auto number = room::Number<unsigned>(room::Field(member, key));
    if (number >= limit) throw std::runtime_error("Invalid roster field: " + std::string(key));
    return std::uint8_t(number);
}

// 按命令行、平台环境、地图同目录和地图上一级目录的顺序查找。文件不存在才尝试下一项，
// 如果找到了却读不出来或校验失败，就报错，避免用另一套装备开局。
std::vector<std::byte> ReadWeapons(std::string_view requested, std::string_view map) {
    namespace fs = std::filesystem;
    if (!requested.empty() && fs::exists(requested)) return room::ReadBytes(requested);
    if (const auto* path = std::getenv("BF_WEAPONS_PATH"); path && *path && fs::exists(path))
        return room::ReadBytes(path);
    if (!map.empty()) {
        const auto dir = fs::path(map).parent_path();
        for (const auto& folder : {dir, dir / ".."}) {
            const auto path = folder / "weapons.simwep";
            if (fs::exists(path)) return room::ReadBytes(path.string());
        }
    }
    return {};
}

#ifdef _WIN32
// Windows PowerShell 5 传参时可能去掉 JSON 里的全部双引号。只给命令行名单的已知键补回引号。
// 令牌仍按十六进制文本解析，前面的零不会丢失。平台通过环境变量传入的 JSON 不走这里。
std::string RestoreRosterKeys(std::string_view json) {
    std::string result;
    while (!json.empty()) {
        const char c = json.front();
        result += c;
        json.remove_prefix(1);
        if (c != '{' && c != ',') continue;
        while (!json.empty() && (json.front() == ' ' || json.front() == '\t')) json.remove_prefix(1);
        for (std::string_view key : {"user_id", "slot_id", "connect_token", "assigned_weapon",
                                     "team_id", "squad_id", "gadget_id", "perk_flags"}) {
            if (json.size() > key.size() && json.starts_with(key) && json[key.size()] == ':') {
                result += room::Quote(key);
                json.remove_prefix(key.size());
                break;
            }
        }
    }
    return result;
}
#endif
} // namespace

// 独服就是专门运行一场对局的程序，不画玩家看到的画面。手动启动和大厅开房都从 main 进入。
// 按开房、开局、结算的顺序读。先核对房间资料并监听端口，再由调度器决定何时推进一小步。
// 每一步都交给同一个 GameAuthority 处理输入、更新世界并发回结果。需要上报的房间最后把战绩交回平台。
int main(int argc, char** argv) try {
    using namespace bf::net;
    DediServerOptions options;
    std::string_view weapons_path;
    if (!ParseOptions(argc, argv, options, weapons_path)) {
        std::fprintf(stderr, "Usage: bf_dedi_svr [--port 27015] [--bots 16] [--fake-rtt 80] [--fake-loss 2] "
            "[--max-ticks N] [--loopback-only] [--map PATH] [--anim PATH] [--weapons PATH] [--match-id ID] "
            "[--report-url URL] [--report-token TOKEN] [--roster-json JSON] [--spawn-preset objectives] "
            "[--mode ID] [--tickets 1..2000] [--respawn-ticks N] [--redeploy-ticks N] [--bleed-interval N] "
            "[--friendly-fire 0|1|true|false] [--squad-size 1..64] [--idle-timeout-sec N]\n");
        return 2;
    }
#ifdef _WIN32
    std::string restored_roster;
    if (options.roster_json.starts_with("[{") && options.roster_json.ends_with("}]") &&
        options.roster_json.find('"') == std::string_view::npos) {
        restored_roster = RestoreRosterKeys(options.roster_json);
        options.roster_json = restored_roster;
    }
#endif
    // 平台可通过子进程环境传入房间号、上报地址和玩家名单。显式给出的非空选项优先。
    const auto env = [](std::string_view& v, const char* key) {
        if (v.empty()) if (const auto* value = std::getenv(key)) v = value;
    };
    env(options.match_id,"BF_MATCH_ID"); env(options.report_url,"BF_REPORT_URL");
    env(options.report_token,"BF_REPORT_TOKEN"); env(options.roster_json,"BF_ROSTER_JSON");
    env(options.map_name,"BF_MAP_NAME");
    const auto map = room::ReadBytes(options.map), anim = room::ReadBytes(options.anim);
    const auto weapons = ReadWeapons(weapons_path, options.map);
    GameAuthority::Roster roster{};
    // 无地图的独立冒烟测试沿用原来的开局方式，不要求大厅名单。有地图且传入名单时才逐人核对。
    // slot_id 是本局座位号，user_id 是平台账号，connect_token 是该玩家连接时要出示的入场票。
    // 一张票应当只对应一个账号和一个座位，三者中任一重复都要拒绝开局。
    if (!map.empty() && !options.roster_json.empty()) {
        // 先让核心校验整个包，再用实际条目数核对名单。没找到包时，默认目录同样能给出数量。
        sim::WeaponCatalog catalog;
        if (!weapons.empty() && !catalog.Load(weapons)) throw std::runtime_error("Invalid weapon pack");
        auto json = options.roster_json;
        while (true) {
            const auto first=json.find('{'), last=json.find('}');
            if (first==json.npos) break;
            if (last==json.npos || last<first) throw std::runtime_error("Invalid roster");
            const auto member=json.substr(first,last-first+1);
            const auto slot=room::Number<unsigned>(room::Field(member,"slot_id"));
            const auto user=room::Number<uint64_t>(room::Field(member,"user_id"));
            const auto token=room::Number<uint64_t>(room::Field(member,"connect_token"),16);
            const auto weapon=room::Number<unsigned>(room::Field(member,"assigned_weapon"));
            if (slot>=roster.size() || roster[slot].token || !token || !user || weapon>=catalog.Count())
                throw std::runtime_error("Invalid roster member");
            for (const auto& r: roster) if (r.token==token || r.user==user) throw std::runtime_error("Duplicate roster member");
            // 道具编号 0 到 3，四种技能各占一位。旧名单没有这两项时仍沿用 0。
            roster[slot] = {user, token, std::uint8_t(weapon),
                RosterValue(member, "team_id", 2), RosterValue(member, "squad_id", roster.size()),
                RosterValue(member, "gadget_id", 4).value_or(0), RosterValue(member, "perk_flags", 16).value_or(0)};
            json.remove_prefix(last+1);
        }
        if (!roster[0].token) throw std::runtime_error("Empty roster");
    }
    // options.tickets 是两队的初始票数，影响比赛胜负，和玩家的入场票用途不同。
    const sim::MatchRuleset ruleset{
        .starting_tickets = std::uint16_t(options.tickets),
        .bleed_interval_ticks = options.bleed_interval_ticks,
        .respawn_ticks = options.respawn_ticks,
        .redeploy_ticks = options.redeploy_ticks,
        .friendly_fire = options.friendly_fire,
        .squad_size = options.squad_size
    };
    auto authority = std::make_unique<GameAuthority>(options.bots,map,anim,roster,ruleset,
                                                     options.spawn_preset=="objectives",weapons);
    const bool report = authority->Tactical() && !options.report_url.empty();
    if (report && (options.match_id.empty() || options.report_token.empty() || !roster[0].token))
        throw std::runtime_error("Missing room reporting credentials");
    // CRC64 是从地图内容算出的校验值。平台若指定了预期值，就在开放端口前检查服务器是否加载了同一份地图。
    if (const char* crc = std::getenv("BF_MAP_CRC64"); crc && *crc && !map.empty() &&
        room::Number<uint64_t>(crc,16) != authority->Handshake().map_crc64)
        throw std::runtime_error("Cooked map CRC mismatch");
    // UDP 负责交换进行中的输入和世界快照。开房及赛后上报走另一条 HTTP 路径；这两类请求的频率差别很大。
    NativeUdpBackend net({options.loopback_only ? "127.0.0.1" : "0.0.0.0", options.port}, authority->Handshake());
    if (!net.IsOpen()) {
        std::fprintf(stderr, "UDP bind failed on port %u\n", unsigned(options.port));
        return 1;
    }
    // 联机测试可在本机模拟网络不稳定。RTT 是一来一回的时间，loss 是丢包比例，收发两个方向都使用这份设置。
    WeakNetConfig weak{.rtt_ms = options.fake_rtt_ms, .drop_percent = options.fake_loss_percent};
    net.SetWeakNetConfig(weak);
    net.SetInboundWeakNetConfig(weak);
    // 这行输出也是给父进程的就绪通知。platform 的 spawner 从中读取端口和地图校验值；下面的 fflush 让它不必等下一批日志才看到。
    std::printf("Listening on UDP %u | 60 Hz | bots=%u | RTT=%.0f ms | loss=%.1f%% | MapCRC64=%016llx | weapons=%zu"
                " | mode=%.*s tickets=%u respawn=%u redeploy=%u bleed=%u friendly_fire=%u squad_size=%u idle_sec=%u\n",
                unsigned(net.LocalPort()), options.bots, weak.rtt_ms, weak.drop_percent,
                static_cast<unsigned long long>(authority->Handshake().map_crc64), authority->WeaponCount(),
                int(options.mode_id.size()), options.mode_id.data(), options.tickets, unsigned(options.respawn_ticks),
                unsigned(options.redeploy_ticks), unsigned(options.bleed_interval_ticks), unsigned(options.friendly_fire),
                unsigned(options.squad_size), options.idle_timeout_sec);
    std::fflush(stdout);
    std::array<TransportStats, kMaxPlayers> peer_previous{};
    DediTickScheduler scheduler;
    auto last_report = DediTickScheduler::Clock::now();
    std::optional<DediTickScheduler::Clock::time_point> empty_since = last_report;
    bool idle = false;
    // 正常分出胜负后再发 18 次结果（60 步每秒，约 0.3 秒）。达到步数上限或因空房退出时不另加时间。
    constexpr unsigned final_broadcasts = 18;
    const auto running = [&] {
        if (idle || (options.max_ticks && authority->Tick() >= options.max_ticks)) return false;
        return !authority->MatchOver() || authority->FinalBroadcasts() < final_broadcasts;
    };
    while (running()) {
        // 调度器用单调时钟测量实际经过的时间，决定本轮到期了几步。即使一次醒来需要补几步，每次 Frame 仍只计算 1/60 秒的游戏时间。
        unsigned batch = scheduler.WaitForNextBatch();
        while (batch-- && running()) {
            const auto start = DediTickScheduler::Clock::now();
            const auto now_us = std::chrono::duration_cast<std::chrono::microseconds>(start.time_since_epoch()).count();
            authority->Frame(net, now_us);
            scheduler.RecordWork(DediTickScheduler::Clock::now() - start);
            if (authority->FinalBroadcasts()) continue;
            // 用真实经过的秒数计时，不卡在模拟步数上。真人一上线就取消本次空房计时，机器人不算在线人数。
            if (options.idle_timeout_sec && !authority->MatchOver()) {
                if (authority->Connected()) empty_since.reset();
                else if (!empty_since) empty_since = start;
                else if (start - *empty_since >= std::chrono::seconds(options.idle_timeout_sec)) {
                    idle = true;
                    std::printf("Idle timeout after %u seconds at tick=%u\n", options.idle_timeout_sec, authority->Tick());
                }
            }
            // 每走 60 步输出一次统计。若中途停顿或补步，实际耗时可能偏离一秒，所以算带宽时要除以实测秒数。
            if (authority->Tick() % 60 == 0) {
                const auto timing = scheduler.GetBudgetReport();
                const auto end = DediTickScheduler::Clock::now();
                const auto seconds = std::chrono::duration<double>(end - last_report).count();
                last_report = end;
                // mean 表示平均工作耗时，p99 是约 99% 采样步都能在其内完成的耗时。比较它们能发现平均值遮住的偶发慢帧。
                std::printf("tick=%u clients=%zu frame mean=%.0f us p99=%.0f us | slot:up/down Kbps (IPv4+UDP)",
                    authority->Tick(), authority->Connected(), timing.avg_us, timing.p99_us);
                for (PeerId peer = 1; peer <= kMaxPlayers; ++peer) {
                    const auto current = net.GetPeerStats(peer);
                    auto& before = peer_previous[peer - 1];
                    if (net.State(peer) == HandshakeState::Connected) {
                        // 这里从玩家角度命名方向。独服收到的是上行、发出的是下行。先用两次累计值相减，再为每包加上 20 字节 IPv4 头和 8 字节 UDP 头。
                        const auto up = current.rx_bytes_total - before.rx_bytes_total +
                            28 * (current.rx_packets_total - before.rx_packets_total);
                        const auto down = current.tx_bytes_total - before.tx_bytes_total +
                            28 * (current.tx_packets_total - before.tx_packets_total);
                        std::printf(" %u:%.2f/%.2f", unsigned(peer - 1), up * 0.008 / seconds, down * 0.008 / seconds);
                    }
                    before = current;
                }
                std::putchar('\n');
                std::fflush(stdout);
            }
        }
    }
    if (authority->FinalBroadcasts())
        std::printf("Match over at tick=%u | final broadcasts=%u\n", authority->Tick(), authority->FinalBroadcasts());
    // 对局循环结束后才整理真实玩家的战绩并上报。这里的 HTTP 等待不会占用前面每一步的模拟时间。
    if (report) {
        const auto hud = authority->Hud();
        const auto winner = hud.winner_team < 2 ? hud.winner_team : (hud.tickets[0] >= hud.tickets[1] ? 0 : 1);
        const auto map_name = options.map_name.empty() ? std::filesystem::path(options.map).stem().string() : std::string(options.map_name);
        // 旧平台会拒绝未知字段。仅在房间下发了扩展规则或分队信息时，按新版格式回送。
        std::string json = "{\"match_id\":" + room::Quote(options.match_id);
        if (std::getenv("BF_MODE_ID") || options.mode_id != "conquest_standard" || roster[0].team_id)
            json += ",\"mode_id\":" + room::Quote(options.mode_id);
        json += ",\"map_name\":" + room::Quote(map_name) + ",\"map_crc64\":" + room::Quote(room::Hex(authority->Handshake().map_crc64)) +
            ",\"winner_team\":" + std::to_string(winner) + ",\"duration_ticks\":" + std::to_string(authority->Tick()) +
            ",\"player_match_stats\":[";
        // 通过同一个槽号 i 把开局名单里的账号和本局的个人战绩配对，跳过没有入场票的槽位。
        bool first=true;
        for (size_t i=0; i<roster.size(); ++i) {
            if (!roster[i].token) continue;
            if (!first) json += ',';
            first=false;
            // 一人可能操控过多名角色，战报按账号汇总，不能只看最初那个角色的计分行。
            const auto& st = authority->HumanStats(i);
            json += "{\"user_id\":" + std::to_string(roster[i].user) + ",\"slot_id\":" + std::to_string(i);
            if (roster[i].team_id) json += ",\"team_id\":" + std::to_string(*roster[i].team_id);
            json += ",\"kills\":" + std::to_string(st.kills) + ",\"deaths\":" + std::to_string(st.deaths) +
                ",\"headshots\":" + std::to_string(st.headshots) + ",\"captures\":" + std::to_string(st.captures) +
                ",\"buildings_broken\":" + std::to_string(st.buildings_broken) + "}";
        }
        json += "]}";
        room::Http(options.report_url,"POST",json,options.report_token);
        std::printf("Match report accepted (200 OK) | tick=%u | winner=%u | tickets=%u:%u | report=%s\n",
            authority->Tick(),unsigned(winner),unsigned(hud.tickets[0]),unsigned(hud.tickets[1]),json.c_str());
        std::fflush(stdout);
    }
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr,"Dedicated server: %s\n",e.what());
    return 1;
}
