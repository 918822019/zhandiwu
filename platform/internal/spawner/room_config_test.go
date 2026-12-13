// 文件导读：独服开房参数、玩家名单 JSON 序列化与标准输出日志截取脱敏的单元测试。
// 小白理解：大厅拉起 bf_dedi_svr.exe 时，靠命令行参数与环境变量下发模式规则、票数和玩家配装，
// 并从独服的标准输出解析 UDP 监听就绪行。本测试确保这些约定不被破坏，且报错日志不泄露入场密钥。
package spawner

import (
	"encoding/json"
	"errors"
	"fmt"
	"slices"
	"strings"
	"testing"

	"platform_srv/internal/catalog"
)

// 验证下发给独服的环境变量与命令行参数，确保模式规则完整传递，且额外参数已含 --tickets 时不会重复追加。
func TestModeSettings(t *testing.T) {
	req := Request{ModeID: "rapid", Port: 27100, Bots: 2, Mode: catalog.ModeEntry{
		ID: "rapid", StartingTickets: 1500, RespawnTicks: 40, RedeployTicks: 20,
		BleedIntervalTicks: 60, FriendlyFire: true, SquadSize: 3,
	}}
	env := roomEnv(Config{}, req, nil)
	for _, want := range []string{
		"BF_MODE_ID=rapid", "BF_RESPAWN_TICKS=40", "BF_REDEPLOY_TICKS=20",
		"BF_BLEED_INTERVAL=60", "BF_FRIENDLY_FIRE=1", "BF_SQUAD_SIZE=3",
	} {
		if !slices.Contains(env, want) {
			t.Errorf("未下发 %s", want)
		}
	}
	req.Mode.FriendlyFire = false
	if !slices.Contains(roomEnv(Config{}, req, nil), "BF_FRIENDLY_FIRE=0") {
		t.Fatal("未显式关闭友军伤害")
	}
	if got := roomEnv(Config{}, Request{ModeID: "rapid"}, nil); !slices.Contains(got, "BF_MODE_ID=rapid") ||
		slices.Contains(got, "BF_SQUAD_SIZE=0") {
		t.Fatalf("仅有模式名时传参有误：%v", got)
	}
	// 检查命令行票数去重：ExtraArgs 没给 --tickets 时自动补上模式默认票数，给了则原样保留。
	for _, extra := range [][]string{nil, {"--tickets", "40"}, {"--tickets=50"}} {
		got := roomArgs(Config{ExtraArgs: extra}, req)
		want := []string{"--port", "27100", "--bots", "2"}
		if extra == nil {
			want = append(want, "--tickets", "1500")
		} else {
			want = append(want, extra...)
		}
		if !slices.Equal(got, want) {
			t.Errorf("票数参数有误，实际 %v，期望 %v", got, want)
		}
	}
}

// 验证 BF_ROSTER_JSON 名单中零值字段（例如 team_id = 0）不会被 omitempty 省略，防止独服误按槽号重算阵营。
func TestRosterFields(t *testing.T) {
	roster, err := json.Marshal([]Player{{SlotID: 1, TeamID: 0, SquadID: 2, GadgetID: 3, PerkFlags: 15}})
	if err != nil {
		t.Fatal(err)
	}
	var players []map[string]any
	if err := json.Unmarshal(roster, &players); err != nil {
		t.Fatal(err)
	}
	for key, want := range map[string]int{"slot_id": 1, "team_id": 0, "squad_id": 2, "gadget_id": 3, "perk_flags": 15} {
		if players[0][key] != float64(want) {
			t.Errorf("名单缺失或写错了 %s：%s", key, roster)
		}
	}
}

// 验证独服输出解析：即使前面出现 2 MB 超长垃圾行也能正常识别后续就绪行，报错时仅保留最后 20 行并对密钥脱敏。
func TestRoomOutputTail(t *testing.T) {
	var input strings.Builder
	input.WriteString(strings.Repeat("x", 2<<20) + "\n")
	input.WriteString("Listening on UDP 27101 | " + strings.Repeat("x", 8192) + " | MapCRC64=ab\n")
	for n := 1; n <= 42; n++ {
		fmt.Fprintf(&input, "日志 %02d\n", n)
	}
	input.WriteString("报错 secretA secretB")
	ready := make(chan string, 1)
	tail := readRoomOutput(strings.NewReader(input.String()), "test", 27101, ready, "secretA", "secretB")
	if len(ready) != 1 || <-ready != "ab" {
		t.Fatal("未收到就绪信息")
	}
	cause := errors.New("异常退出")
	wrapped := tail.wrap(cause)
	if !errors.Is(wrapped, cause) || tail.wrap(nil) != nil {
		t.Fatal("错误类型或正常退出结果被改变")
	}
	lines := strings.Split(wrapped.Error(), "\n")
	if len(lines) != 21 || lines[1] != "日志 24" || lines[19] != "日志 42" ||
		lines[20] != "报错 [已隐藏] [已隐藏]" {
		t.Fatal(wrapped)
	}
}
