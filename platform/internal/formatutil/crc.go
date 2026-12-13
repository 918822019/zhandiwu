// Package formatutil 只处理文本格式，让读取清单和启动房间的代码共用同一套规则。
package formatutil

import (
	"fmt"
	"strconv"
	"strings"
)

// NormalizeCRC 把十六进制校验值统一写成 16 位小写文本。例如 0XAb 和 ab 都会得到 00000000000000ab。
func NormalizeCRC(raw string) (string, error) {
	// 先转成小写，再去掉可选的 0x 前缀。按 64 位无符号整数读取，数值太大或含有非法字符都会报错。
	s := strings.TrimPrefix(strings.ToLower(raw), "0x")
	v, err := strconv.ParseUint(s, 16, 64)
	if err != nil {
		return "", fmt.Errorf("invalid map CRC64")
	}
	return fmt.Sprintf("%016x", v), nil
}
