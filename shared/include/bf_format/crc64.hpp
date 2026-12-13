#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace bf_format {

// 地图、动作和装备文件共用一个 16 字节的头，校验范围从第 17 个字节开始。
inline constexpr std::size_t kAssetHeaderSize = 16;
inline constexpr std::uint64_t kCrc64EcmaPoly = 0x42F0E1EBA9EA3693ULL;
inline constexpr std::uint32_t kFnv1aOffset = 2166136261u;
inline constexpr std::uint32_t kFnv1aPrime = 16777619u;

// 小端序把低位放在前面。例如先读 0x34 再读 0x12，合起来就是 0x1234。
// 越界时返回零。零也可能是合法值，所以解析器仍要按格式检查字段长度。
inline constexpr std::uint64_t ReadLittle(std::span<const std::byte> bytes,
                                          std::size_t offset, std::size_t size) noexcept {
    if (size > sizeof(std::uint64_t) || offset > bytes.size() || size > bytes.size() - offset) {
        return 0;
    }
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < size; ++i) {
        value |= std::to_integer<std::uint64_t>(bytes[offset + i]) << (8 * i);
    }
    return value;
}

inline std::uint64_t ReadLittle(std::span<const std::uint8_t> bytes,
                                std::size_t offset, std::size_t size) noexcept {
    return ReadLittle(std::as_bytes(bytes), offset, size);
}

// CRC-64/ECMA-182 从零开始，每输入一个字节就按高位到低位处理八次。
// 逐字节接口也能给内置地图算校验值，省去先拼出完整文件的空间。
inline constexpr std::uint64_t AddCrc64Byte(std::uint64_t crc, std::uint8_t byte) noexcept {
    crc ^= std::uint64_t(byte) << 56;
    for (int bit = 0; bit < 8; ++bit) {
        crc = (crc >> 63) ? (crc << 1) ^ kCrc64EcmaPoly : crc << 1;
    }
    return crc;
}

inline constexpr std::uint64_t Crc64(std::span<const std::byte> bytes) noexcept {
    std::uint64_t crc = 0;
    for (const auto byte : bytes) {
        crc = AddCrc64Byte(crc, std::to_integer<std::uint8_t>(byte));
    }
    return crc;
}

inline std::uint64_t Crc64(std::span<const std::uint8_t> bytes) noexcept {
    return Crc64(std::as_bytes(bytes));
}

// 只传标识本身的长度，末尾的零和定长字段里的补位都不参与计算。
inline constexpr std::uint32_t Fnv1a32(const char* data, std::size_t len) noexcept {
    std::uint32_t hash = kFnv1aOffset;
    for (std::size_t i = 0; i < len; ++i) {
        hash = (hash ^ static_cast<unsigned char>(data[i])) * kFnv1aPrime;
    }
    return hash;
}

struct AssetHeader {
    std::uint16_t version = 0;
    std::uint16_t field = 0; // 地图保留值、动作采样率或装备条数，由各格式分别判断。
    std::uint64_t crc64 = 0;
};

// 先看前四个字节能否识别文件，再检查正文有没有损坏。
// 两项都通过才交出结果。out_payload 借用原文件，读取期间要保留原来的内存。
inline bool ParseAndVerifyHeader(std::span<const std::byte> bytes, const char (&magic)[5],
                                 AssetHeader& out_header, std::span<const std::byte>& out_payload) noexcept {
    if (bytes.size() < kAssetHeaderSize || std::memcmp(bytes.data(), magic, 4) != 0) {
        return false;
    }
    const auto payload = bytes.subspan(kAssetHeaderSize);
    const auto crc = ReadLittle(bytes, 8, 8);
    if (crc != Crc64(payload)) return false;

    out_header = {std::uint16_t(ReadLittle(bytes, 4, 2)), std::uint16_t(ReadLittle(bytes, 6, 2)), crc};
    out_payload = payload;
    return true;
}

} // namespace bf_format
