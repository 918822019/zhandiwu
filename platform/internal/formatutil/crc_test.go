// 文件导读：CRC64 文本归一化工具（NormalizeCRC）的单元测试。
// 小白理解：地图清单、独服日志和房票都用 16 位小写十六进制字符串表示地图 CRC64，
// 本测试确认不同前缀/大小写/前导零写法能被统一归一化，且非法输入会被严格拒绝。
package formatutil

import "testing"

// 正常样例：无论带不带 0x/0X 前缀、大小写或省去/多写前导零，只要能放进 64 位无符号整数，结果都统一为 16 位小写。
func TestNormalizeCRC(t *testing.T) {
	for _, tc := range []struct{ raw, want string }{
		{"0", "0000000000000000"},
		{"ab", "00000000000000ab"},
		{"0XAb", "00000000000000ab"},
		{"0x000000000000000ab", "00000000000000ab"},
		{"0123456789abcdef", "0123456789abcdef"},
		{"FEDCBA9876543210", "fedcba9876543210"},
		{"0xFFFFFFFFFFFFFFFF", "ffffffffffffffff"},
	} {
		if got, err := NormalizeCRC(tc.raw); err != nil || got != tc.want {
			t.Errorf("NormalizeCRC(%q) = %q, %v; want %q", tc.raw, got, err, tc.want)
		}
	}
}

// 异常样例：空串、前后空格、正负号、下划线、非十六进制字母以及超过 64 位的溢出值必须全部报错拒绝。
func TestNormalizeCRCRejectsInvalidInput(t *testing.T) {
	for _, raw := range []string{"", "0x", "0X", "0x0x1", " ab", "ab ", "-1", "+1", "1_2", "g", "10000000000000000"} {
		if got, err := NormalizeCRC(raw); got != "" || err == nil || err.Error() != "invalid map CRC64" {
			t.Errorf("NormalizeCRC(%q) = %q, %v", raw, got, err)
		}
	}
}
