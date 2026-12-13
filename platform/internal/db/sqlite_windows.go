//go:build windows

// 本文件是模块 1（平台服务）在 Windows 上读写 SQLite 的部分，编译器按开头的标记选择它。
// db.go 交来 SQL 和参数，这里调用系统自带的 winsqlite3.dll，把结果逐行复制回 Go。
// 一次查询只借用连接，结束时释放查询语句。整个服务停机时才关闭连接。
package db

import (
	"errors"
	"fmt"
	"runtime"
	"syscall"
	"unsafe"
)

// DLL 是系统提供的函数库。NewProc 按函数名找到入口，后文通过 Call 把参数交给对应函数。
var dll = syscall.NewLazyDLL("winsqlite3.dll")
var (
	openV2      = dll.NewProc("sqlite3_open_v2")
	execSQL     = dll.NewProc("sqlite3_exec")
	prepare     = dll.NewProc("sqlite3_prepare_v2")
	step        = dll.NewProc("sqlite3_step")
	resetStmt   = dll.NewProc("sqlite3_reset")
	finalize    = dll.NewProc("sqlite3_finalize")
	closeDB     = dll.NewProc("sqlite3_close")
	errmsg      = dll.NewProc("sqlite3_errmsg")
	bindInt     = dll.NewProc("sqlite3_bind_int64")
	bindText    = dll.NewProc("sqlite3_bind_text")
	bindNull    = dll.NewProc("sqlite3_bind_null")
	bindCount   = dll.NewProc("sqlite3_bind_parameter_count")
	columnCount = dll.NewProc("sqlite3_column_count")
	columnName  = dll.NewProc("sqlite3_column_name")
	columnType  = dll.NewProc("sqlite3_column_type")
	columnInt   = dll.NewProc("sqlite3_column_int64")
	columnText  = dll.NewProc("sqlite3_column_text")
	columnBytes = dll.NewProc("sqlite3_column_bytes")
	busyTimeout = dll.NewProc("sqlite3_busy_timeout")
	changes     = dll.NewProc("sqlite3_changes")

	kernel       = syscall.NewLazyDLL("kernel32.dll")
	stringLength = kernel.NewProc("lstrlenA")
	copyMemory   = kernel.NewProc("RtlMoveMemory")
)

// handle 是“句柄”，相当于系统给这条连接分配的编号，之后查表和关闭都靠它找到同一连接。
type winDB struct{ handle uintptr }

// 字段名和错误消息以零字节结尾。请 Windows 先数出前面的字节数，实际字段值则直接使用 SQLite 提供的长度。
func cstring(ptr uintptr) string {
	if ptr == 0 {
		return ""
	}
	n, _, _ := stringLength.Call(ptr)
	return readText(ptr, n)
}

// SQLite 拥有原始内存，读取下一行就可能改变内容。让系统把这段字节复制到 Go 的切片中，再交给上层长期使用。
func readText(ptr, n uintptr) string {
	if n == 0 {
		return ""
	}
	b := make([]byte, n)
	copyMemory.Call(uintptr(unsafe.Pointer(&b[0])), ptr, n)
	return string(b)
}

// 主连接允许读写和建库，查询连接只读。两种连接都保留 SQLite 自带的互斥保护。
func openBackend(path string) (backend, error) {
	return openWindowsDB(path, 0x2|0x4|0x10000)
}

func openReader(path string) (backend, error) {
	d, err := openWindowsDB(path, 0x1|0x10000)
	if err != nil {
		return nil, err
	}
	if err := d.script(connectionPragmas); err != nil {
		return nil, errors.Join(err, d.close())
	}
	return d, nil
}

// 这套函数调用约定针对 64 位 Windows。先验证指针宽度并载入系统 SQLite，再创建连接。初始化失败时也回收可能已产生的句柄。
func openWindowsDB(path string, flags uintptr) (*winDB, error) {
	if unsafe.Sizeof(uintptr(0)) != 8 {
		return nil, fmt.Errorf("winsqlite3 adapter requires 64-bit Windows")
	}
	if err := dll.Load(); err != nil {
		return nil, fmt.Errorf("load winsqlite3.dll: %w", err)
	}
	p, err := syscall.BytePtrFromString(path)
	if err != nil {
		return nil, fmt.Errorf("encode SQLite file path: %w", err)
	}
	d := &winDB{}
	rc, _, _ := openV2.Call(uintptr(unsafe.Pointer(p)), uintptr(unsafe.Pointer(&d.handle)), flags, 0)
	runtime.KeepAlive(p)
	if rc == 0 {
		// 文件被其他连接短暂占用时，最多等待 5000 毫秒再报告忙碌。
		rc, _, _ = busyTimeout.Call(d.handle, 5000)
	}
	if rc != 0 {
		err = d.failure(rc)
		if d.handle != 0 {
			err = errors.Join(err, d.close())
		}
		return nil, err
	}
	return d, nil
}

// 若还没有有效句柄，只能报告原始返回码。连接已建立时才可安全地向 SQLite 询问错误消息。
func (d *winDB) failure(rc uintptr) error {
	if d.handle == 0 {
		return fmt.Errorf("SQLite error %d", rc)
	}
	p, _, _ := errmsg.Call(d.handle)
	return fmt.Errorf("SQLite error %d: %s", rc, cstring(p))
}

// 正常关闭后把本地句柄置零。若 SQLite 报错，保留句柄以从数据库读取出错原因。
func (d *winDB) close() error {
	rc, _, _ := closeDB.Call(d.handle)
	if rc != 0 {
		return d.failure(rc)
	}
	d.handle = 0
	return nil
}

// 将完整 SQL 脚本交由同一原生连接执行，适合建表及事务控制语句。返回码不为零时，从该连接读取 SQLite 给出的具体错误。
func (d *winDB) script(sql string) error {
	p, err := syscall.BytePtrFromString(sql)
	if err != nil {
		return err
	}
	rc, _, _ := execSQL.Call(d.handle, uintptr(unsafe.Pointer(p)), 0, 0, 0)
	runtime.KeepAlive(p)
	if rc != 0 {
		return d.failure(rc)
	}
	return nil
}

// 上层持有数据库锁，其他请求不会在更新和读取行数之间插入另一条写操作。
func (d *winDB) update(sql string, args ...any) (int64, error) {
	if _, err := d.query(sql, args...); err != nil {
		return 0, err
	}
	n, _, _ := changes.Call(d.handle)
	return int64(n), nil
}

// 把 SQL 编译成可执行的语句。谁借用句柄，谁负责在退出时调用 finalize 归还。
func (d *winDB) prepareStatement(sql string) (uintptr, error) {
	p, err := syscall.BytePtrFromString(sql)
	if err != nil {
		return 0, err
	}
	var stmt uintptr
	rc, _, _ := prepare.Call(d.handle, uintptr(unsafe.Pointer(p)), ^uintptr(0), uintptr(unsafe.Pointer(&stmt)), 0)
	runtime.KeepAlive(p)
	if rc != 0 {
		return 0, d.failure(rc)
	}
	// 仅有空白或注释的 SQL 不生成语句，后续函数需要有效的句柄才能工作。
	if stmt == 0 {
		return 0, errors.New("empty SQLite statement")
	}
	return stmt, nil
}

// bind 填入占位符，step 逐行取结果。defer 让 finalize 在退出时自动释放语句，出错也不例外。
func (d *winDB) query(sql string, args ...any) ([]row, error) {
	stmt, err := d.prepareStatement(sql)
	if err != nil {
		return nil, err
	}
	defer finalize.Call(stmt)
	if err := d.bind(stmt, args); err != nil {
		return nil, err
	}
	var rows []row
	var names []string
	for {
		rc, _, _ := step.Call(stmt)
		switch rc {
		case 101: // SQLITE_DONE，已经读完。写语句没有数据行时也会直接到这里。
			return rows, nil
		case 100: // SQLITE_ROW，当前有一行可以读取。
			// 同一条查询的各行共用列名，读到第一行时只复制一次。
			if names == nil {
				names, err = columnNames(stmt)
				if err != nil {
					return nil, err
				}
			}
			r, err := readRow(stmt, names)
			if err != nil {
				return nil, err
			}
			rows = append(rows, r)
		default:
			return nil, d.failure(rc)
		}
	}
}

// 先核对问号数量，避免漏传参数时 SQLite 把漏掉的值默认为 NULL（空值）。
func (d *winDB) bind(stmt uintptr, args []any) error {
	count, _, _ := bindCount.Call(stmt)
	if count != uintptr(len(args)) {
		return errors.New("SQLite parameter count mismatch")
	}
	for i, a := range args {
		// Go 切片第一个参数是 args[0]，SQLite 第一个占位符从 1 编号。这里统一加一，下面三种参数类型就能按同一位置绑定。
		index := uintptr(i + 1)
		var rc uintptr
		switch v := a.(type) {
		case int64:
			rc, _, _ = bindInt.Call(stmt, index, uintptr(v))
		case string:
			// 连空字符串也补一个末尾零字节，这样 &b[0] 总是有效的地址。
			b := append([]byte(v), 0)
			// len(v) 是 UTF-8 字节数，例如一个“中”占 3 字节。最后一个参数要求 SQLite 在调用期间复制文本。
			// KeepAlive 让 Go 保留原始字节，直到复制完成。
			rc, _, _ = bindText.Call(stmt, index, uintptr(unsafe.Pointer(&b[0])), uintptr(len(v)), ^uintptr(0))
			runtime.KeepAlive(b)
		case nil:
			rc, _, _ = bindNull.Call(stmt, index)
		default:
			return fmt.Errorf("unsupported SQLite parameter %T", a)
		}
		if rc != 0 {
			return d.failure(rc)
		}
	}
	return nil
}

func columnNames(stmt uintptr) ([]string, error) {
	n, _, _ := columnCount.Call(stmt)
	names := make([]string, n)
	for i := range names {
		name, _, _ := columnName.Call(stmt, uintptr(i))
		if name == 0 {
			return nil, fmt.Errorf("read SQLite column name %d", i)
		}
		names[i] = cstring(name)
	}
	return names, nil
}

// 每列按 SQLite 返回的类型读取。项目只用整数、文本和空值，遇到其他类型就报错，避免悄悄丢数据。
func readRow(stmt uintptr, names []string) (row, error) {
	r := make(row, len(names))
	for index, key := range names {
		i := uintptr(index)
		typ, _, _ := columnType.Call(stmt, i)
		switch typ {
		case 1: // INTEGER
			value, _, _ := columnInt.Call(stmt, i)
			r[key] = int64(value)
		case 3: // TEXT
			value, _, _ := columnText.Call(stmt, i)
			if value == 0 {
				return nil, fmt.Errorf("read SQLite text column %q", key)
			}
			length, _, _ := columnBytes.Call(stmt, i)
			r[key] = readText(value, length)
		case 5: // NULL
			r[key] = nil
		default:
			return nil, fmt.Errorf("unexpected SQLite column type %d", typ)
		}
	}
	return r, nil
}

// BEGIN IMMEDIATE 开始写事务。多条 SQL 共用本连接，任一步出错便回滚，只有全部成功才提交。
func (d *winDB) batch(stmts []statement) (err error) {
	if err := d.script("BEGIN IMMEDIATE"); err != nil {
		return fmt.Errorf("begin transaction: %w", err)
	}
	// err 是函数返回给调用方的错误。事务开始后，无论是执行语句还是提交失败，退出时都要撤销未提交的改动。
	defer func() {
		if err != nil {
			if rollbackErr := d.script("ROLLBACK"); rollbackErr != nil {
				err = errors.Join(err, fmt.Errorf("rollback transaction: %w", rollbackErr))
			}
		}
	}()
	for i := 0; i < len(stmts); {
		// 一份战报里每位玩家使用相同的 INSERT。把连续相同的语句一起交给 SQLite，只编译一次。
		end := i + 1
		for end < len(stmts) && stmts[end].sql == stmts[i].sql {
			end++
		}
		if err := d.executeGroup(stmts[i:end]); err != nil {
			return fmt.Errorf("execute transaction statements %d..%d: %w", i+1, end, err)
		}
		i = end
	}
	if err := d.script("COMMIT"); err != nil {
		return fmt.Errorf("commit transaction: %w", err)
	}
	return nil
}

// reset 保留上一轮的参数，所以每轮都让 bind 核对个数并覆盖全部参数。失败立即交给外层回滚。
func (d *winDB) executeGroup(group []statement) error {
	stmt, err := d.prepareStatement(group[0].sql)
	if err != nil {
		return err
	}
	defer finalize.Call(stmt)
	for i, s := range group {
		if i > 0 {
			if rc, _, _ := resetStmt.Call(stmt); rc != 0 {
				return d.failure(rc)
			}
		}
		if err := d.bind(stmt, s.args); err != nil {
			return err
		}
		if rc, _, _ := step.Call(stmt); rc != 101 { // 写入完成时 SQLite 返回 SQLITE_DONE。
			return d.failure(rc)
		}
	}
	return nil
}
