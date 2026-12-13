#pragma once
#include "baker_math_convert.hpp"
#include "bf_format/crc64.hpp"
#include <bit>
#include <filesystem>
#include <span>
#include <limits>
#include <stdexcept>

namespace bf::baker {
// 先在内存中把各字段拼成连续的字节，再统一加文件头。地图、动画和装备包共用这一套写法。
using Bytes=std::vector<std::uint8_t>;
// 保留原来的调用方式。写文件和读文件都从同一位置开始计算校验值。
using bf_format::kAssetHeaderSize;
using bf_format::Crc64;

// 文件约定用小端序，最低的一个字节先写。显式指定字节数，两端即使使用不同编译器，也不必猜结构体里有多少填充字节。
// 例如 Put(bytes, 0x1234, 2) 依次追加 0x34、0x12。调用方应先确认数值能装进指定宽度。
inline void Put(Bytes& bytes,std::uint64_t value,unsigned count) {
    for (unsigned i=0;i<count;++i) bytes.push_back(static_cast<std::uint8_t>(value>>(i*8)));
}
// 把浮点编码的 32 位原样写入；如果先转换成整数数值，坐标的小数部分就会丢失。
inline void PutFloat(Bytes& bytes,float f) {
    static_assert(sizeof(float)==4 && std::numeric_limits<float>::is_iec559);
    Put(bytes,std::bit_cast<std::uint32_t>(f),4);
}
// 把 XYZ 依次追加到字节数组，逐分量写入可避开结构体潜在的填充字节。
inline void PutVec(Bytes& bytes,Vec3 v) { PutFloat(bytes,v.x); PutFloat(bytes,v.y); PutFloat(bytes,v.z); }
// 按从 0 开始的文件偏移读，0..3 是格式标记，4..5 是版本，6..7 是地图保留值 0、动画采样率 60 或武器条数。
// 8..15 是 CRC64，16 起才是参与计算的负载。magic 的第 5 个字符是字符串结束符，不写进文件。
Bytes Wrap(const char (&magic)[5],std::uint16_t field,const Bytes& payload,std::uint16_t version=1);
// 输入应是 Wrap 返回的完整文件。调用方须先创建父目录，同名文件会被覆盖。
void WriteBinary(const std::filesystem::path& path,const Bytes& bytes);
} // namespace bf::baker
