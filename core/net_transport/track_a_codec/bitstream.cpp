#include "bitstream.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace bf::net {
namespace {

constexpr auto kMaxBufferBytes = std::numeric_limits<std::size_t>::max() / 8;

// 位读写器的整数容器是 64 位，只接受 1 到 64 位；零宽字段不能用这个接口占位。
bool ValidBitCount(std::uint32_t bits) { return bits >= 1 && bits <= 64; }

// 取低若干位全为 1 的掩码。64 位是特殊情况，直接返回全一值，避免把一个 64 位整数左移 64 位。
std::uint64_t BitMask(std::uint32_t bits) {
    return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}

// 浮点量化需要两个有限且严格递增的端点，相等时区间宽度为零，无法据此编码。
bool ValidRange(float minimum, float maximum) {
    return std::isfinite(minimum) && std::isfinite(maximum) && minimum < maximum;
}

} // namespace

// capacity 的单位是字节，内部游标的单位是位。先检查乘 8 会否溢出，再把调用者缓冲的有效容量记下来。
BitWriter::BitWriter(std::uint8_t* buffer, std::size_t capacity) : buffer_(buffer) {
    overflow_error_ = capacity > kMaxBufferBytes || (buffer == nullptr && capacity != 0);
    bit_capacity_ = overflow_error_ ? 0 : capacity * 8;
}

// 先检查空间再推进游标，错误标记会一直保留到此对象被替换。上层因此可以拒绝整个未写完的包。
bool BitWriter::Reserve(std::size_t num_bits) {
    overflow_error_ |= num_bits > bit_capacity_ - bit_position_;
    return !overflow_error_;
}

// 把 value 的低 num_bits 位追加到当前游标，每次最多填完一个字节。跨字节就右移已写部分继续，已写入的低位保留；容量不足时整次不写。
bool BitWriter::WriteBits(std::uint64_t value, std::uint32_t num_bits) {
    if (!ValidBitCount(num_bits) || !Reserve(num_bits)) {
        overflow_error_ = true;
        return false;
    }
    while (num_bits != 0) {
        const auto offset = std::uint32_t(bit_position_ % 8);
        const auto chunk = std::min(num_bits, 8 - offset);
        auto& byte = buffer_[bit_position_ / 8];
        const auto previous = offset == 0 ? 0u : unsigned(byte);
        byte = std::uint8_t(previous | ((value & BitMask(chunk)) << offset));
        value >>= chunk;
        bit_position_ += chunk;
        num_bits -= chunk;
    }
    return true;
}

// 有符号值需要预留符号位。例如 3 位只表示 -4 到 3，4 会直接失败。通过范围检查后沿用无符号写法输出低位的补码。
bool BitWriter::WriteSignedBits(std::int64_t value, std::uint32_t num_bits) {
    if (!ValidBitCount(num_bits)) {
        overflow_error_ = true;
        return false;
    }
    if (num_bits < 64) {
        const auto limit = INT64_C(1) << (num_bits - 1);
        if (value < -limit || value >= limit) {
            overflow_error_ = true;
            return false;
        }
    }
    return WriteBits(std::uint64_t(value), num_bits);
}

// 量化把连续区间映射到固定个数的整数编码，例如用 8 位把区间映射到 0 至 255。接收端用同一区间反推近似值，以精度换字节数。
bool BitWriter::WriteQuantizedFloat(float value, float minimum, float maximum, std::uint32_t num_bits) {
    if (!ValidBitCount(num_bits) || !ValidRange(minimum, maximum) || !std::isfinite(value)) {
        overflow_error_ = true;
        return false;
    }
    const auto max_code = BitMask(num_bits);
    const double unit = (double(std::clamp(value, minimum, maximum)) - minimum) /
                        (double(maximum) - minimum);
    const double code = std::round(unit * double(max_code));
    // UINT64_MAX 在 double 中可能舍入到 2^64，先钳制再转整数。
    return WriteBits(code >= double(max_code) ? max_code : std::uint64_t(code), num_bits);
}

// 不满一个字节的尾部补零。接收端会检查这些零位，随后双方就可从同一字节边界开始传整段数据。
bool BitWriter::AlignToByte() {
    const auto padding = std::uint32_t((8 - bit_position_ % 8) % 8);
    return padding == 0 ? !overflow_error_ : WriteBits(0, padding);
}

// 整段写入要求游标已对齐，先检查完整长度再复制。大小为零允许源指针为空，因此空字段不触发错误。
bool BitWriter::WriteBytes(const std::uint8_t* data, std::size_t size) {
    if (bit_position_ % 8 != 0 || (data == nullptr && size != 0) ||
        size > kMaxBufferBytes || !Reserve(size * 8)) {
        overflow_error_ = true;
        return false;
    }
    if (size != 0) {
        std::memmove(buffer_ + bit_position_ / 8, data, size);
        bit_position_ += size * 8;
    }
    return true;
}

// 读取器只借用字节区，不创建副本。Reserve 将位数不足记录为持续错误，上层解码完成前须让原数据保持有效。
BitReader::BitReader(const std::uint8_t* buffer, std::size_t capacity) : buffer_(buffer) {
    overflow_error_ = capacity > kMaxBufferBytes || (buffer == nullptr && capacity != 0);
    bit_capacity_ = overflow_error_ ? 0 : capacity * 8;
}

// 先确认余下的位足够读取。一旦越界，错误会保留，后面即使请求更少的位也会返回失败。
bool BitReader::Reserve(std::size_t num_bits) {
    overflow_error_ |= num_bits > bit_capacity_ - bit_position_;
    return !overflow_error_;
}

// 与写端相反，每次从当前字节取出还能读取的一段，再左移拼到结果。越界返回 0 并置错，合法数据为 0 时需靠 Overflow 区分。
std::uint64_t BitReader::ReadBits(std::uint32_t num_bits) {
    if (!ValidBitCount(num_bits) || !Reserve(num_bits)) {
        overflow_error_ = true;
        return 0;
    }
    std::uint64_t value = 0;
    std::uint32_t shift = 0;
    while (num_bits != 0) {
        const auto offset = std::uint32_t(bit_position_ % 8);
        const auto chunk = std::min(num_bits, 8 - offset);
        value |= ((std::uint64_t(buffer_[bit_position_ / 8]) >> offset) & BitMask(chunk)) << shift;
        shift += chunk;
        bit_position_ += chunk;
        num_bits -= chunk;
    }
    return value;
}

// 先取字段的原始低位，再用字段最高位恢复负号。例如 3 位的 111 应读为 -1，不应读成 7。
std::int64_t BitReader::ReadSignedBits(std::uint32_t num_bits) {
    const auto raw = ReadBits(num_bits);
    if (overflow_error_) {
        return 0;
    }
    const auto sign = UINT64_C(1) << (num_bits - 1);
    return std::bit_cast<std::int64_t>((raw ^ sign) - sign);
}

// 用和发送端相同的区间与位宽把整数码还原为近似浮点值。若两端约定不同，包的字节完全正确也会得到错误的数值。
float BitReader::ReadQuantizedFloat(float minimum, float maximum, std::uint32_t num_bits) {
    if (!ValidRange(minimum, maximum)) {
        overflow_error_ = true;
        return 0.0f;
    }
    const auto code = ReadBits(num_bits);
    if (overflow_error_) {
        return 0.0f;
    }
    const double unit = double(code) / double(BitMask(num_bits));
    return float(std::lerp(double(minimum), double(maximum), unit));
}

// 丢弃剩余对齐位之前先检查它们全为零。遇到非零尾位可能意味着协议字段错位，整包应视为失败。
bool BitReader::AlignToByte() {
    const auto padding = std::uint32_t((8 - bit_position_ % 8) % 8);
    if (padding != 0 && ReadBits(padding) != 0) {
        overflow_error_ = true; // 与编码器的零填充策略一致。
    }
    return !overflow_error_;
}

// 先验证对齐、目标缓冲和剩余容量。全部合法才复制并推进游标，失败不会向目标写一半数据。
bool BitReader::ReadBytes(std::uint8_t* data, std::size_t size) {
    if (bit_position_ % 8 != 0 || (data == nullptr && size != 0) ||
        size > kMaxBufferBytes || !Reserve(size * 8)) {
        overflow_error_ = true;
        return false;
    }
    if (size != 0) {
        std::memmove(data, buffer_ + bit_position_ / 8, size);
        bit_position_ += size * 8;
    }
    return true;
}

} // namespace bf::net
