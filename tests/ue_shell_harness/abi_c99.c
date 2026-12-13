#include "sim_ffi_c_abi.h"

// ABI 是两边读写同一块内存的约定。这里用 C99 编译器读取镜像头，再让 C++ 测试程序调用本函数。
// sizeof 检查整份数据占多少字节，offsetof 检查从开头数多少字节才是某个字段。
// 例如把两个同样大的字段互换，结构体总大小可能没变，但读取 rtt_ms 的位置可能已经错了。
int bf_abi_c99_check(void) {
    SimInputCmd input = {0};
    SimRenderView view = {0};
    SimLocalUiExtras extras = {0};
    return input.client_tick == 0 && view.active_player_count == 0 &&
           extras.respawn_ticks == 0 && sizeof(SimLocalUiExtras) == 24 &&
           offsetof(SimLocalUiExtras, rtt_ms) == 8 &&
           offsetof(SimLocalUiExtras, dropped_packets) == 20 &&
           SIM_COORD_LH_ZUP_CENTIMETERS == 1 && SIM_MAX_PLAYERS == 64;
}
