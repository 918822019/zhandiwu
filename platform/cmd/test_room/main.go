// test_room 是一个专门用于验收的模拟房间，能让测试在没有地图和物理模拟的情况下跑完整个开房流程。
// 在五模块架构中，它配合模块 1（平台服务）测试，临时代替真正的对局服务器。
// 平台启动本程序并交来名单 → 房间绑定 UDP 端口、打印就绪行 → 逐人验票 → 提交战报并退出。
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net"
	"net/http"
	"os"
	"strings"
	"time"

	"platform_srv/internal/db"
	"platform_srv/internal/spawner"
)

// 本机模拟房间串行发送请求，每次都完整读完回复。退出时关闭这条测试连接，
// 避免系统继续为已结束的进程保留 TCP 连接。这个设置只用于验收，和正式独服无关。
func dialRoomTest(ctx context.Context, network, addr string) (net.Conn, error) {
	var dialer net.Dialer
	conn, err := dialer.DialContext(ctx, network, addr)
	if err != nil {
		return nil, err
	}
	if tcp, ok := conn.(*net.TCPConn); ok {
		if err := tcp.SetLinger(0); err != nil {
			_ = conn.Close()
			return nil, err
		}
	}
	return conn, nil
}

var client = &http.Client{Timeout: 10 * time.Second, Transport: &http.Transport{DialContext: dialRoomTest}}

// 测试房间把 JSON 请求发回平台，并核对应答码。重复入场、无效战报等用例会主动期望失败状态码，所以只收到响应还不代表通过。
func post(url string, v any, want int) []byte {
	// v 的类型是 any，可以传入不同格式的验票数据和战报。Marshal 把它们编码成 HTTP 请求所需的 JSON。
	b, err := json.Marshal(v)
	if err != nil {
		log.Fatal(err)
	}
	req, err := http.NewRequest(http.MethodPost, url, bytes.NewReader(b))
	if err != nil {
		log.Fatal(err)
	}
	req.Header.Set("Content-Type", "application/json")
	// Bearer 表示持有这个令牌就能证明身份。这里用平台交给本房间的专属凭据，玩家的登录令牌不能代替它。
	req.Header.Set("Authorization", "Bearer "+os.Getenv("BF_REPORT_TOKEN"))
	resp, err := client.Do(req)
	if err != nil {
		log.Fatal(err)
	}
	// defer 表示在函数返回时再关闭响应体。先读完数据再关闭，方便后续请求复用连接。
	defer resp.Body.Close()
	body, _ := io.ReadAll(resp.Body)
	if resp.StatusCode != want {
		log.Fatalf("expected %d got %d: %s", want, resp.StatusCode, body)
	}
	return body
}

func main() {
	// flag 先登记能使用的命令行选项，Parse 再读取平台实际传入的值，例如 --port 27100。
	port := flag.Int("port", 0, "UDP port")
	bots := flag.Int("bots", 0, "bot count")
	// 兼容真实房间的启动参数。测试只探测端口占用，下面统一在本机的全部 IPv4 地址上绑定。
	flag.Bool("loopback-only", false, "loopback")
	// 和真实独服一样接收地图路径。模拟房间只用环境变量里的地图名和校验值，不需要加载地图文件。
	flag.String("map", "", "map path")
	// 平台按模式下发初始票数。模拟房间接受同一个参数，结算数据仍由固定样例生成。
	flag.Int("tickets", 0, "模式初始票数")
	delay := flag.Duration("delay", 4*time.Second, "hold room open for acceptance inspection")
	flag.Parse()
	// 平台用环境变量传递本局真人名单。Unmarshal 把 JSON 还原成 Go 中可逐个读取的玩家列表。
	var roster []spawner.Player
	if err := json.Unmarshal([]byte(os.Getenv("BF_ROSTER_JSON")), &roster); err != nil {
		log.Fatal(err)
	}
	if len(roster) == 0 || len(roster)+*bots > 64 {
		log.Fatal("invalid roster")
	}
	crc := os.Getenv("BF_MAP_CRC64")
	if crc == "" {
		// 测试房间不加载真实地图，平台没指定校验值时用一个固定样例。
		crc = "0123456789abcdef"
	}
	sock, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4zero, Port: *port})
	if err != nil {
		log.Fatal(err)
	}
	defer sock.Close()
	defer client.CloseIdleConnections()
	// 先绑定再打印这一行。平台会从中提取端口和地图校验值，再确认该端口确实已被占用。
	fmt.Printf("Listening on UDP %d | 60 Hz | bots=%d | MapCRC64=%s\n", *port, *bots, crc)
	// 验票和战报都发给启动本房间的平台，两者共用同一个 HTTP 服务地址。
	reportURL := os.Getenv("BF_REPORT_URL")
	// 同一入场令牌连续兑换两次，预期依次返回 200、409；后面还会分别提交无效、有效和重复的结算记录。
	redeemURL := strings.TrimSuffix(reportURL, "match/report") + "matchmaking/redeem"
	for _, p := range roster {
		q := map[string]string{"match_id": os.Getenv("BF_MATCH_ID"), "connect_token": p.ConnectToken}
		// 从环境变量读到的名单和平台验票结果必须逐字段一致，也包括队号、道具和技能。
		var redeemed spawner.Player
		if err := json.Unmarshal(post(redeemURL, q, 200), &redeemed); err != nil || redeemed != p {
			log.Fatal("入场名单和验票结果不一致")
		}
		post(redeemURL, q, 409)
	}
	// 给外部验收脚本留出时间，检查房间进程、CPU 绑定和大厅里的房间列表。
	time.Sleep(*delay)
	// 根据每个人的槽位生成可预测的统计数据，脚本能据此检查数据库记录是否写给了正确的玩家。
	report := db.Report{MatchID: os.Getenv("BF_MATCH_ID"), ModeID: os.Getenv("BF_MODE_ID"), MapName: os.Getenv("BF_MAP_NAME"), MapCRC64: crc, WinnerTeam: 1, DurationTicks: 7200}
	for _, p := range roster {
		report.Players = append(report.Players, db.PlayerStats{UserID: p.UserID, SlotID: p.SlotID, TeamID: &p.TeamID, Kills: int64(p.SlotID + 3),
			Deaths: 2, Headshots: 1, Captures: 4, BuildingsBroken: 5})
	}
	// 64 人的槽位从 0 到 63。故意写入 64，平台应拒绝整份战报，不能只保存其中一部分。
	report.Players[0].SlotID = 64
	post(reportURL, report, 400)
	// 改回正确的槽位后应保存成功（200），再次提交同一份结果应提示已处理（409），防止重复计分。
	report.Players[0].SlotID = 0
	post(reportURL, report, 200)
	post(reportURL, report, 409)
}
