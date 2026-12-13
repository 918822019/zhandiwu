#pragma once

#include <cstddef>
#include <cstdint>

namespace bf::net {

// 位按低位优先写入。多字节整数和浮点位型同样先写最低有效位。
// 网络协议会按字段实际所需位数打包，例如一个开关只需 1 位。写入方与读取方必须同意字段顺序、位宽和对齐位置，否则后续字段都会错位。
class BitWriter {
public:
    BitWriter(std::uint8_t* buffer, std::size_t capacity);

    [[nodiscard]] bool WriteBits(std::uint64_t value, std::uint32_t num_bits);
    // 协议里的布尔开关只占一位，与后续字段共用字节；返回值告诉编码器缓冲区是否还能写入。
    [[nodiscard]] bool WriteBool(bool value) { return WriteBits(value, 1); }
    [[nodiscard]] bool WriteSignedBits(std::int64_t value, std::uint32_t num_bits);
    [[nodiscard]] bool WriteQuantizedFloat(float value, float minimum, float maximum, std::uint32_t num_bits);
    [[nodiscard]] bool AlignToByte();
    [[nodiscard]] bool WriteBytes(const std::uint8_t* data, std::size_t size);

    // 编码结束后检查这个标志，防止把已写入一部分、后续字段越界的数据作为完整包发送。
    [[nodiscard]] bool Overflow() const { return overflow_error_; }
    // 返回写游标跨过的位数，适合比较字段编码的实际成本，单位不是字节。
    [[nodiscard]] std::size_t BitsWritten() const { return bit_position_; }
    // 实际发送按整字节计数。最后一字节只用了一位也必须计入长度，因此要向上取整。
    [[nodiscard]] std::size_t BytesWritten() const { return (bit_position_ + 7) / 8; }

private:
    [[nodiscard]] bool Reserve(std::size_t num_bits);

    std::uint8_t* buffer_;
    std::size_t bit_capacity_ = 0;
    std::size_t bit_position_ = 0;
    bool overflow_error_ = false;
};

// 读取器借用输入缓冲区，按位推进游标。读出的 0 也可能是越界失败时的返回值，解码器需一并检查 Overflow。
class BitReader {
public:
    BitReader(const std::uint8_t* buffer, std::size_t capacity);

    [[nodiscard]] std::uint64_t ReadBits(std::uint32_t num_bits);
    // 布尔字段从当前游标取一位。若读取失败也可能得到 false，完成整包后还需检查 Overflow。
    [[nodiscard]] bool ReadBool() { return ReadBits(1) != 0; }
    [[nodiscard]] std::int64_t ReadSignedBits(std::uint32_t num_bits);
    [[nodiscard]] float ReadQuantizedFloat(float minimum, float maximum, std::uint32_t num_bits);
    [[nodiscard]] bool AlignToByte();
    // 字节读写要求先对齐。失败时目标字节缓冲保持原值。
    [[nodiscard]] bool ReadBytes(std::uint8_t* data, std::size_t size);

    // 读取端用这个标志区分截断包和合法的零值，出错后应放弃本次解码结果。
    [[nodiscard]] bool Overflow() const { return overflow_error_; }
    // 返回距离读取上限还剩多少位，已失败时统一报零，不能据此继续读下一个字段。
    [[nodiscard]] std::size_t BitsRemaining() const { return overflow_error_ ? 0 : bit_capacity_ - bit_position_; }

private:
    [[nodiscard]] bool Reserve(std::size_t num_bits);

    const std::uint8_t* buffer_;
    std::size_t bit_capacity_ = 0;
    std::size_t bit_position_ = 0;
    bool overflow_error_ = false;
};

} // namespace bf::net
