package spawner

import (
	"bufio"
	"fmt"
	"io"
	"log"
	"strings"
)

// 这个小数组像钟面一样循环使用。写满后，下一行只覆盖最老的一行。
type outputTail struct {
	lines [20]string
	next  int
	count int
}

func (t *outputTail) add(line string) {
	t.lines[t.next] = line
	t.next = (t.next + 1) % len(t.lines)
	t.count = min(t.count+1, len(t.lines))
}

// 从最早保留的那一行开始读。%w 让调用方仍可以用 errors.Is 检查原始错误。
func (t *outputTail) wrap(err error) error {
	if err == nil || t.count == 0 {
		return err
	}
	var out strings.Builder
	first := (t.next + len(t.lines) - t.count) % len(t.lines)
	for i := 0; i < t.count; i++ {
		out.WriteByte('\n')
		out.WriteString(t.lines[(first+i)%len(t.lines)])
	}
	return fmt.Errorf("%w，房间最后 %d 行输出：%s", err, t.count, out.String())
}

// 即使子进程意外打印了环境变量，也不能把房间凭证和入场票据写进平台日志。
func (r Request) credentials() []string {
	values := []string{r.ReportToken}
	for _, player := range r.Players {
		values = append(values, player.ConnectToken)
	}
	return values
}

// 普通日志一次读完。较长的就绪行仍按旧规则解析到 1 MiB，超过上限则读到换行再继续，不让管道堵住。
func readOutputLine(reader *bufio.Reader) (string, error) {
	part, more, err := reader.ReadLine()
	if !more {
		return string(part), err
	}
	var line strings.Builder
	for {
		if line.Len()+len(part) > 1<<20 {
			for more {
				_, more, _ = reader.ReadLine()
			}
			return "[超长日志已省略]", nil
		}
		line.Write(part)
		if !more {
			return line.String(), nil
		}
		part, more, err = reader.ReadLine()
		if err != nil && err != io.EOF {
			return "", err
		}
	}
}

func readRoomOutput(stdout io.Reader, matchID string, port int, ready chan<- string, secrets ...string) outputTail {
	var pairs []string
	for _, value := range secrets {
		if value != "" {
			pairs = append(pairs, value, "[已隐藏]")
		}
	}
	hide := strings.NewReplacer(pairs...)
	prefix := fmt.Sprintf("Listening on UDP %d ", port)
	var tail outputTail
	reader := bufio.NewReaderSize(stdout, 4096)
	for {
		line, err := readOutputLine(reader)
		if err != nil {
			if err != io.EOF {
				log.Printf("房间 %s 读取日志失败：%v", matchID, err)
			}
			return tail
		}
		clean := hide.Replace(line)
		// 先隐藏完整凭据，再截断很长的日志，避免留下半截令牌或让每个房间长期占用大块内存。
		if len(clean) > 4096 {
			clean = strings.ToValidUTF8(clean[:4096], "") + "…"
		}
		tail.add(clean)
		if strings.HasPrefix(line, "Match report accepted (200 OK) |") {
			log.Printf("room %s %s", matchID, clean)
		}
		if ready == nil || !strings.HasPrefix(line, prefix) {
			continue
		}
		_, crc, ok := strings.Cut(line, "MapCRC64=")
		if fields := strings.Fields(crc); ok && len(fields) > 0 {
			// 只通知一次，之后继续读到管道关闭，避免房间因管道写满而卡住。
			ready <- fields[0]
			ready = nil
		}
	}
}
