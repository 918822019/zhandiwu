//go:build linux

// 本文件是模块 1（平台服务）在 Linux 上读写 SQLite 的部分，编译器按开头的标记选择它。
// db.go 交来 SQL 和参数，这里启动 sqlite3 命令行程序，把查询输出的 JSON 转成 Go 能读取的数据行。
// 写入一场比赛时，整份战报的 SQL 一起发给同一个子进程，方便出错时整批撤销。
package db

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os/exec"
	"strconv"
	"strings"
)

// path 指向数据库文件，bin 指向 sqlite3 可执行文件。只读查询和写事务分开启动。
type cliDB struct {
	path, bin string
	readOnly  bool
}

// Linux 后端查找 sqlite3 程序并保存路径。后续每次操作单独启动子进程，所以此刻无需保持一个常驻的数据库连接。
func openBackend(path string) (backend, error) {
	bin, err := exec.LookPath("sqlite3")
	if err != nil {
		return nil, fmt.Errorf("SQLite CLI required on Linux: %w", err)
	}
	return &cliDB{path: path, bin: bin}, nil
}

func openReader(path string) (backend, error) {
	bin, err := exec.LookPath("sqlite3")
	if err != nil {
		return nil, err
	}
	return &cliDB{path: path, bin: bin, readOnly: true}, nil
}

// 每次调用 sqlite3 都单独启动进程，因此关闭后端时没有常驻数据库连接需要释放。
func (d *cliDB) close() error { return nil }

// -batch 让程序直接读入指令，-bail 让它遇错就退出，-json 让查询结果按 JSON 格式输出。
func (d *cliDB) run(sql string) ([]byte, error) {
	args := []string{"-batch", "-bail", "-json"}
	if d.readOnly {
		args = append(args, "-readonly")
	}
	cmd := exec.Command(d.bin, append(args, d.path)...)
	// 子进程每次都会重新连接。用 .timeout 避免 PRAGMA busy_timeout 多输出一行数据。
	// .explain off 让查询计划也按 JSON 输出，方便和 Windows 共用同一套检查。
	cmd.Stdin = strings.NewReader(".timeout 5000\n.explain off\n" + connectionPragmas + sql + "\n")
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	// Output 会等待子进程结束并收回资源。错误信息单独放进 stderr，避免干扰后面解析正常输出。
	result, err := cmd.Output()
	if err != nil {
		return nil, fmt.Errorf("sqlite3: %w: %s", err, stderr.String())
	}
	return result, nil
}

// 执行无须返回数据行的 SQL，例如创建表。忽略正常输出，但仍把失败原因交还给调用者。
func (d *cliDB) script(sql string) error {
	_, err := d.run(sql)
	return err
}

// 这里只替换项目预定义 SQL 的占位符。把文本参数先转为十六进制字节再转回 TEXT，输入中的引号也会作为字段值传入。
func interpolate(sql string, args []any) (string, error) {
	parts := strings.Split(sql, "?")
	if len(parts) != len(args)+1 {
		return "", fmt.Errorf("SQLite parameter count mismatch")
	}
	var b strings.Builder
	for i, a := range args {
		b.WriteString(parts[i])
		switch v := a.(type) {
		case int64:
			b.WriteString(strconv.FormatInt(v, 10))
		case string:
			b.WriteString("CAST(X'" + hex.EncodeToString([]byte(v)) + "' AS TEXT)")
		case nil:
			b.WriteString("NULL")
		default:
			return "", fmt.Errorf("unsupported SQLite parameter %T", a)
		}
	}
	b.WriteString(parts[len(parts)-1])
	return b.String() + ";\n", nil
}

// 没有匹配的行时 sqlite3 可能不输出任何内容，此时直接返回空结果，避免把空白交给 JSON 解码器。
func (d *cliDB) query(sql string, args ...any) ([]row, error) {
	s, err := interpolate(sql, args)
	if err != nil {
		return nil, err
	}
	out, err := d.run(s)
	if err != nil {
		return nil, err
	}
	if len(bytes.TrimSpace(out)) == 0 {
		return nil, nil
	}
	var rows []row
	dec := json.NewDecoder(bytes.NewReader(out))
	// 查询结果绕经一层 JSON。保留原始数字再转 int64，可让较大的整数账号也精确往返，避免先转浮点数时丢失末几位。
	dec.UseNumber()
	if err = dec.Decode(&rows); err != nil {
		return nil, fmt.Errorf("decode SQLite JSON: %w", err)
	}
	for _, r := range rows {
		for k, v := range r {
			if n, ok := v.(json.Number); ok {
				r[k], err = n.Int64()
				if err != nil {
					return nil, fmt.Errorf("decode SQLite integer column %q: %w", k, err)
				}
			}
		}
	}
	return rows, nil
}

// Linux 上每次 query 都会换一条连接。把更新和行数查询一起交给同一进程，才能读到刚才更新的结果。
func (d *cliDB) update(sql string, args ...any) (int64, error) {
	rows, err := d.query(sql+"; SELECT changes() AS affected", args...)
	if err != nil {
		return 0, err
	}
	if len(rows) != 1 {
		return 0, fmt.Errorf("missing SQLite update count")
	}
	return rows[0]["affected"].(int64), nil
}

// 先把所有语句拼在同一个 BEGIN 和 COMMIT 之间，再一次性交给 sqlite3。若逐条启动子进程，后一条会换连接，整场战报便不能一起提交。
func (d *cliDB) batch(stmts []statement) error {
	var b strings.Builder
	b.WriteString("BEGIN IMMEDIATE;\n")
	for i, s := range stmts {
		q, err := interpolate(s.sql, s.args)
		if err != nil {
			return fmt.Errorf("prepare transaction statement %d: %w", i+1, err)
		}
		b.WriteString(q)
	}
	b.WriteString("COMMIT;\n")
	// 一旦某条语句失败，-bail 让进程在 COMMIT 前退出，连接关闭时 SQLite 自动撤销本次未提交的改动。
	return d.script(b.String())
}
