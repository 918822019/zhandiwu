#pragma once

#include "net_common.hpp"

#include <array>
#include <span>

namespace bf::net {

inline constexpr std::size_t kInputRedundancy = 3;

// 同一包携带最新输入及至多两个紧邻的旧输入，使接收方在个别 UDP 包丢失后仍有机会补到命令。last_recv_server_tick 是另一方向的快照确认。
struct InputBundle {
    std::uint32_t last_recv_server_tick = 0;
    std::uint8_t count = 0;
    std::array<NetInputCmd, kInputRedundancy> commands{}; // T、T-1、T-2，允许帧号回绕。
};

// 返回实际 UDP 载荷字节数，0 表示参数无效或缓冲不足。
[[nodiscard]] std::size_t EncodeInputBundle(const InputBundle& bundle, std::span<std::uint8_t> packet);
// 失败时保留 out 原值。
[[nodiscard]] bool DecodeInputBundle(std::span<const std::uint8_t> packet, InputBundle& out);

} // namespace bf::net
