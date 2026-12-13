#pragma once

#include <cstddef>

/// 复用 Jolt 分配器与 C++ new 的计数入口，世界须在窗口开启前构造。
// 用一对花括号圈住需要测量的代码，并在其中创建这个对象。启动时预留空间和对局中途临时申请空间可以分别观察。
class AllocationWindow {
public:
    AllocationWindow();
    ~AllocationWindow();
    AllocationWindow(const AllocationWindow&) = delete;
    AllocationWindow& operator=(const AllocationWindow&) = delete;
};

[[nodiscard]] std::size_t TrackedAllocations();
