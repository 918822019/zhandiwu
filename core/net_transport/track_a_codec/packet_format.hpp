#pragma once

#include "bitstream.hpp"
#include "net_common.hpp"

#include <algorithm>
#include <array>
#include <span>

namespace bf::net::detail {

inline constexpr std::size_t kEnvelopeBits = 56;
inline constexpr std::size_t kChecksumBytes = 4;
inline constexpr std::size_t kMaxDatagramBytes = kMaxPacketBytes - 1;

// CRC-32/ISO-HDLC。表在编译期生成，校验值为小端。
inline constexpr auto kCrc32Table = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < table.size(); ++index) {
        auto state = index;
        for (int bit = 0; bit < 8; ++bit) {
            state = (state >> 1) ^ ((state & 1u) != 0 ? 0xEDB88320u : 0u);
        }
        table[index] = state;
    }
    return table;
}();

// 从开头到结尾遍历有效字节，按表更新 32 位校验值。写包时记录它，读包时用相同范围重算，两者不同就不能信任负载。
inline std::uint32_t Crc32(std::span<const std::uint8_t> bytes) {
    std::uint32_t crc = UINT32_MAX;
    for (const auto value : bytes) {
        crc = kCrc32Table[(crc ^ value) & 0xffu] ^ (crc >> 8);
    }
    return ~crc;
}

// 取调用者缓冲与协议上限中较小的那个长度，再预留校验和的 4 个字节。返回的视图决定后续写字段时可用的空间。
inline std::span<std::uint8_t> WritablePayload(std::span<std::uint8_t> packet) {
    const auto size = std::min(packet.size(), kMaxDatagramBytes);
    return packet.first(size > kChecksumBytes ? size - kChecksumBytes : 0);
}

// 共同包头从四个可识别字节开始，随后写协议版本和消息种类。输入包和快照包用相同的头形状，类型值决定怎么读余下内容。
inline bool WriteEnvelope(BitWriter& writer, WireMsgType type) {
    // 魔数以可直接阅读的 ASCII 顺序发送，其后数值为低位优先。
    return writer.WriteBits(kProtocolMagic >> 24, 8) &&
           writer.WriteBits(kProtocolMagic >> 16, 8) &&
           writer.WriteBits(kProtocolMagic >> 8, 8) &&
           writer.WriteBits(kProtocolMagic, 8) &&
           writer.WriteBits(kProtocolVersion, 16) &&
           writer.WriteBits(static_cast<std::uint8_t>(type), 8);
}

// 先把最后一个字段补到字节边界，再计算到此为止的 CRC，按小端写入尾部。成功返回含校验值的整包字节数，失败返回 0。
inline std::size_t FinishPacket(BitWriter& writer, std::span<std::uint8_t> packet) {
    if (packet.size() < kChecksumBytes || !writer.AlignToByte() ||
        writer.BytesWritten() > WritablePayload(packet).size()) {
        return 0;
    }
    const auto size = writer.BytesWritten();
    const auto crc = Crc32(packet.first(size));
    for (std::size_t i = 0; i < kChecksumBytes; ++i) {
        packet[size + i] = std::uint8_t(crc >> (8 * i));
    }
    return size + kChecksumBytes;
}

// 先读共同的包头，确认协议标记、版本和消息类型，再核对 CRC。CRC 能发现传输损坏，不能用来证明发送者身份。
inline bool OpenPacket(std::span<const std::uint8_t> packet, WireMsgType type, BitReader& reader) {
    if (packet.size() < kEnvelopeBits / 8 + kChecksumBytes || packet.size() > kMaxDatagramBytes) {
        return false;
    }
    const auto payload = packet.first(packet.size() - kChecksumBytes);
    reader = BitReader(payload.data(), payload.size());
    std::uint32_t magic = 0;
    for (int i = 0; i < 4; ++i) {
        magic = (magic << 8) | std::uint32_t(reader.ReadBits(8));
    }
    if (magic != kProtocolMagic || reader.ReadBits(16) != kProtocolVersion ||
        reader.ReadBits(8) != static_cast<std::uint8_t>(type)) {
        return false;
    }
    std::uint32_t expected = 0;
    for (std::size_t i = 0; i < kChecksumBytes; ++i) {
        expected |= std::uint32_t(packet[payload.size() + i]) << (8 * i);
    }
    return Crc32(payload) == expected;
}

// 最后只允许编码器产生的补零对齐位；之后还有整字节未读就拒绝，避免错误格式仅因前缀看起来正确而被接受。
inline bool AtPacketEnd(BitReader& reader) {
    return reader.AlignToByte() && reader.BitsRemaining() == 0;
}

} // namespace bf::net::detail
