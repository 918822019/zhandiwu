#include "allocation_window.hpp"

#include <Jolt/Jolt.h>
#include <Jolt/Core/Memory.h>

#include <algorithm>
#include <cstdlib>
#include <new>

#ifdef _WIN32
#include <malloc.h>
#endif

namespace {

// 这个计数器属于当前线程。读到零说明测量区间内该线程没有经过被统计的分配入口，不能由此推断整个进程从未分配内存。
thread_local bool track_allocations = false;
thread_local std::size_t tracked_allocations = 0;

// bool 转为整数时 true 是 1、false 是 0，因此只有测量窗口开启时才增加当前线程的计数。
void CountAllocation() {
    tracked_allocations += track_allocations;
}

// 对齐分配可能使用与普通 malloc 不同的接口。Windows 的 _aligned_malloc 必须配对 _aligned_free，下面所有对齐 delete 共用这一处。
void ReleaseAligned(void* pointer) {
#ifdef _WIN32
    _aligned_free(pointer);
#else
    std::free(pointer);
#endif
}

} // namespace

// Jolt 自有分配器另行挂钩。这里只替换无头验收程序的 C++ 分配入口。
void* operator new(std::size_t size) {
    CountAllocation();
    if (void* pointer = std::malloc(std::max(size, std::size_t{1}))) {
        return pointer;
    }
    throw std::bad_alloc{};
}

// 普通数组共用上面的标量分配入口。一次数组分配只在该入口记一次，与元素数无关。
void* operator new[](std::size_t size) { return ::operator new(size); }
// 普通对象的内存来自 malloc，销毁后以 free 归还。释放操作不增加分配计数。
void operator delete(void* pointer) noexcept { std::free(pointer); }
// 普通数组也由 malloc 提供原始内存，元素析构由 C++ 在调用此处之前处理。
void operator delete[](void* pointer) noexcept { std::free(pointer); }
// 编译器可能把对象大小一起传给释放函数。free 只需要地址，因此这个重载不读取大小。
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
// 带大小的数组释放与无大小的版本配对同一种分配器，大小参数无需另作处理。
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }

void* operator new(std::size_t size, std::align_val_t alignment) {
    CountAllocation();
    const auto bytes = static_cast<std::size_t>(alignment);
#ifdef _WIN32
    void* pointer = _aligned_malloc(std::max(size, std::size_t{1}), bytes);
#else
    const auto remainder = size % bytes;
    if (remainder != 0 && size > SIZE_MAX - (bytes - remainder)) {
        throw std::bad_alloc{};
    }
    // aligned_alloc 要求大小也是对齐值的整数倍。先排除加法溢出，再向上补齐，以便小对象也能按要求的边界放置。
    const auto rounded = remainder == 0 ? size : size + bytes - remainder;
    void* pointer = std::aligned_alloc(bytes, std::max(rounded, bytes));
#endif
    if (pointer != nullptr) {
        return pointer;
    }
    throw std::bad_alloc{};
}

// 过度对齐的数组沿用对齐分配入口，保留调用者给出的对齐边界，同时纳入测量。
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
// 释放对齐对象时走平台专用分支，确保与申请该内存的接口相配。
void operator delete(void* pointer, std::align_val_t) noexcept { ReleaseAligned(pointer); }
// 对齐数组也必须按对齐分配的约定释放，不能在所有平台一律用普通 free。
void operator delete[](void* pointer, std::align_val_t) noexcept { ReleaseAligned(pointer); }
// 这是编译器同时提供对象大小和对齐信息的版本；释放原始块时 ReleaseAligned 只需地址。
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { ReleaseAligned(pointer); }
// 兼容带大小的对齐数组释放表达式，复用同一个平台对齐内存释放函数。
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { ReleaseAligned(pointer); }

namespace {

JPH::AllocateFunction original_allocate;
JPH::ReallocateFunction original_reallocate;
JPH::AlignedAllocateFunction original_aligned_allocate;

} // namespace

// Jolt 也有自己的内存申请入口；暂时换成带计数的函数，再调用原函数完成申请。离开测量区间时析构函数会换回去。
AllocationWindow::AllocationWindow() {
    original_allocate = JPH::Allocate;
    original_reallocate = JPH::Reallocate;
    original_aligned_allocate = JPH::AlignedAllocate;
    JPH::Allocate = [](std::size_t size) {
        CountAllocation();
        return original_allocate(size);
    };
    JPH::Reallocate = [](void* pointer, std::size_t old_size, std::size_t new_size) {
        CountAllocation();
        return original_reallocate(pointer, old_size, new_size);
    };
    JPH::AlignedAllocate = [](std::size_t size, std::size_t alignment) {
        CountAllocation();
        return original_aligned_allocate(size, alignment);
    };
    tracked_allocations = 0;
    track_allocations = true;
}

// 离开测量作用域时先停止计数，再把三个 Jolt 回调恢复为原值。后面的断言和日志开销就不会算进刚测完的物理步。
AllocationWindow::~AllocationWindow() {
    track_allocations = false;
    JPH::Allocate = original_allocate;
    JPH::Reallocate = original_reallocate;
    JPH::AlignedAllocate = original_aligned_allocate;
}

// 读取当前线程最近一次测量窗口的计数。窗口析构会停表，但保留数值供测试断言。
std::size_t TrackedAllocations() {
    return tracked_allocations;
}
