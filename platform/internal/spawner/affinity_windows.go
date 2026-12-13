//go:build windows

// 本文件负责 Windows 下的 CPU 亲和性绑定，也就是限定房间进程可以在哪些 CPU 上运行。
// 在五模块架构中，这一步属于模块 1 的开房流程。匹配器会把实际选中的节点号写进玩家的票据。
// 先创建暂停的进程 → 挑选同组内可用的 CPU → 设置并复查 → 恢复执行，任一步失败都要清理。
package spawner

import (
	"fmt"
	"os/exec"
	"sync/atomic"
	"syscall"
	"unsafe"
)

// Windows 把查询线程、设置 CPU 等功能放在系统库里。NewProc 按函数名登记，第一次调用时才查找入口。
var kernel = syscall.NewLazyDLL("kernel32.dll")
var (
	highestNode    = kernel.NewProc("GetNumaHighestNodeNumber")
	nodeMask       = kernel.NewProc("GetNumaNodeProcessorMaskEx")
	getMask        = kernel.NewProc("GetProcessAffinityMask")
	setMask        = kernel.NewProc("SetProcessAffinityMask")
	openProcess    = kernel.NewProc("OpenProcess")
	snapshot       = kernel.NewProc("CreateToolhelp32Snapshot")
	threadFirst    = kernel.NewProc("Thread32First")
	threadNext     = kernel.NewProc("Thread32Next")
	openThread     = kernel.NewProc("OpenThread")
	getThreadGroup = kernel.NewProc("GetThreadGroupAffinity")
	resumeThread   = kernel.NewProc("ResumeThread")
	createJob      = kernel.NewProc("CreateJobObjectW")
	setJobInfo     = kernel.NewProc("SetInformationJobObject")
	assignJob      = kernel.NewProc("AssignProcessToJobObject")
)

// 这两个结构体要和 Windows 约定的字段顺序及大小一致，系统会通过指针把数据直接写到这块内存里。
type groupAffinity struct {
	Mask     uintptr
	Group    uint16
	Reserved [3]uint16
}
type threadEntry struct {
	Size, Usage, ThreadID, OwnerPID uint32
	BasePri, DeltaPri               int32
	Flags                           uint32
}

// Windows 读取的是整块 JOBOBJECT_EXTENDED_LIMIT_INFORMATION。只设置限制标志，其他字段保持 0。
type jobLimits struct {
	ProcessTime, JobTime           int64
	LimitFlags                     uint32
	MinWorkingSet, MaxWorkingSet   uintptr
	ActiveProcesses                uint32
	Affinity                       uintptr
	PriorityClass, SchedulingClass uint32
	// 32 位 Windows 也要求下面这组计数从 8 的倍数位置开始。
	_                        [8 - unsafe.Sizeof(uintptr(0))]byte
	IOCounters               [6]uint64
	ProcessMemory, JobMemory uintptr
	PeakProcess, PeakJob     uintptr
}

// 每间房独占一个作业，房间退出就释放它。句柄不让子进程继承，大厅崩溃时系统会自动关闭它。
func newRoomJob() (syscall.Handle, error) {
	h, _, e := createJob.Call(0, 0)
	if h == 0 {
		return 0, fmt.Errorf("CreateJobObjectW: %w", e)
	}
	const (
		jobObjectExtendedLimitInformation = 9
		jobObjectLimitKillOnJobClose      = 0x2000 // JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
	)
	limits := jobLimits{LimitFlags: jobObjectLimitKillOnJobClose}
	ok, _, e := setJobInfo.Call(h, jobObjectExtendedLimitInformation, uintptr(unsafe.Pointer(&limits)), unsafe.Sizeof(limits))
	if ok == 0 {
		_ = syscall.CloseHandle(syscall.Handle(h))
		return 0, fmt.Errorf("SetInformationJobObject: %w", e)
	}
	return syscall.Handle(h), nil
}

// 多个请求可能同时开房。atomic 让计数器的“加一并取值”一次完成，避免并发更新时丢掉一次加法。
var nextNode atomic.Uint64

// CREATE_SUSPENDED 要求系统先暂停房间的初始线程，等 CPU 选好后才开始执行房间代码。
func command(bin string, args []string) (*exec.Cmd, int, error) {
	cmd := exec.Command(bin, args...)
	const createSuspended = 0x4
	cmd.SysProcAttr = &syscall.SysProcAttr{CreationFlags: createSuspended}
	return cmd, -1, nil
}

// 进程里执行代码的任务称为线程。查看系统线程清单的快照，用房间的进程号 PID 找到刚创建的线程。
func initialThread(pid uint32) (syscall.Handle, error) {
	h, _, e := snapshot.Call(0x4, 0) // TH32CS_SNAPTHREAD
	if h == ^uintptr(0) {
		return 0, fmt.Errorf("thread snapshot: %w", e)
	}
	// 句柄是系统交给程序的资源编号。defer 确保函数无论在哪一行返回，都能把快照句柄交还给系统。
	defer syscall.CloseHandle(syscall.Handle(h))
	entry := threadEntry{Size: uint32(unsafe.Sizeof(threadEntry{}))}
	ok, _, e := threadFirst.Call(h, uintptr(unsafe.Pointer(&entry)))
	for ok != 0 {
		if entry.OwnerPID == pid {
			// 只申请恢复执行和查询线程信息所需的权限。线程句柄交给调用者，用完由它关闭。
			t, _, e := openThread.Call(0x0002|0x0040, 0, uintptr(entry.ThreadID))
			if t == 0 {
				return 0, fmt.Errorf("OpenThread: %w", e)
			}
			return syscall.Handle(t), nil
		}
		entry.Size = uint32(unsafe.Sizeof(threadEntry{}))
		ok, _, e = threadNext.Call(h, uintptr(unsafe.Pointer(&entry)))
	}
	if e != syscall.ERROR_NO_MORE_FILES {
		return 0, fmt.Errorf("enumerate threads for PID %d: %w", pid, e)
	}
	return 0, fmt.Errorf("initial thread not found for PID %d", pid)
}

// 掩码是用一串二进制位表示的集合。系统同时返回整机和当前进程的范围，这里只需要进程的那一份。
func processMask(p uintptr) (uintptr, error) {
	var allowed, system uintptr
	ok, _, e := getMask.Call(p, uintptr(unsafe.Pointer(&allowed)), uintptr(unsafe.Pointer(&system)))
	if ok == 0 {
		return 0, fmt.Errorf("GetProcessAffinityMask: %w", e)
	}
	return allowed, nil
}

// NUMA 节点把 CPU 与距离较近的内存组织在一起。Windows 这里仅限制进程可用的 CPU，内存仍由系统分配。
func bindNode(p uintptr, group groupAffinity) (int, error) {
	allowed, err := processMask(p)
	if err != nil {
		return -1, err
	}
	if allowed == 0 {
		allowed = group.Mask
	}
	var high uint32
	ok, _, e := highestNode.Call(uintptr(unsafe.Pointer(&high)))
	if ok == 0 {
		return -1, fmt.Errorf("GetNumaHighestNodeNumber: %w", e)
	}
	start := nextNode.Add(1) - 1
	count := uint64(high) + 1
	// 不同处理器组里相同的位号代表不同的 CPU，只在初始线程所在的组内轮流挑节点。
	for i := uint64(0); i < count; i++ {
		n := (start + i) % count
		var a groupAffinity
		ok, _, _ = nodeMask.Call(uintptr(n), uintptr(unsafe.Pointer(&a)))
		if ok == 0 || a.Group != group.Group {
			continue
		}
		// 掩码里每一位对应本处理器组的一颗逻辑 CPU。例如节点允许 0011、进程允许 0110，按位与得到 0010，只能使用两边都允许的那一颗。
		mask := a.Mask & allowed
		if mask == 0 {
			continue
		}
		ok, _, e = setMask.Call(p, mask)
		if ok == 0 {
			return -1, fmt.Errorf("SetProcessAffinityMask: %w", e)
		}
		// 设置后再读一次，区分“查询失败”和“查到的 CPU 范围不符合要求”。
		actual, err := processMask(p)
		if err != nil {
			return -1, fmt.Errorf("verify process affinity: %w", err)
		}
		if actual != mask {
			return -1, fmt.Errorf("process affinity verification failed: got %#x, want %#x", actual, mask)
		}
		return int(n), nil
	}
	return -1, fmt.Errorf("no usable single-node CPU mask in processor group %d", group.Group)
}

func startPinned(cmd *exec.Cmd, _ int) (int, func(), error) {
	job, err := newRoomJob()
	if err != nil {
		return -1, nil, err
	}
	release := func() { _ = syscall.CloseHandle(job) }
	node, err := startInJob(cmd, job)
	if err != nil {
		release()
		return -1, nil, err
	}
	return node, release, nil
}

func startInJob(cmd *exec.Cmd, job syscall.Handle) (node int, err error) {
	if err = cmd.Start(); err != nil {
		return -1, err
	}
	// 此时进程已经存在。后面任何一步出错，都要终止并等待它退出，防止留下一个永远挂起的房间。
	defer func() {
		if err != nil {
			_ = cmd.Process.Kill()
			_ = cmd.Wait()
		}
	}()
	// 加入作业还需设置配额和终止进程的权限。仅向本次刚启动的进程申请。
	const setQuota = 0x0100
	p, _, e := openProcess.Call(0x0200|0x0400|setQuota|syscall.PROCESS_TERMINATE, 0, uintptr(cmd.Process.Pid))
	if p == 0 {
		return -1, fmt.Errorf("OpenProcess: %w", e)
	}
	defer syscall.CloseHandle(syscall.Handle(p))
	// 必须在恢复主线程之前加入作业，绑定失败时由上面的 defer 收回暂停中的房间。
	ok, _, e := assignJob.Call(uintptr(job), p)
	if ok == 0 {
		return -1, fmt.Errorf("AssignProcessToJobObject: %w", e)
	}
	t, err := initialThread(uint32(cmd.Process.Pid))
	if err != nil {
		return -1, err
	}
	defer syscall.CloseHandle(t)
	var group groupAffinity
	ok, _, e = getThreadGroup.Call(uintptr(t), uintptr(unsafe.Pointer(&group)))
	if ok == 0 {
		return -1, fmt.Errorf("GetThreadGroupAffinity: %w", e)
	}
	node, err = bindNode(p, group)
	if err != nil {
		return -1, err
	}
	// ResumeThread 返回调用前的挂起计数。期望值为 1，减到 0 表示初始线程现在可以执行房间代码。
	prev, _, e := resumeThread.Call(uintptr(t))
	if uint32(prev) == ^uint32(0) {
		return -1, fmt.Errorf("ResumeThread: %w", e)
	}
	if uint32(prev) != 1 {
		return -1, fmt.Errorf("ResumeThread: unexpected previous count %d", prev)
	}
	return node, nil
}
