#include "binary_writer.hpp"
#include <fstream>

namespace bf::baker {
// 头部固定 16 字节，依次保存 4 字节文件标记、2 字节版本、2 字节格式字段和 8 字节内容校验值。
// 只把文件头后面的内容交给共享校验函数，这样核心读回时能算出相同的值。
Bytes Wrap(const char (&magic)[5],std::uint16_t field,const Bytes& payload,std::uint16_t version) {
    Bytes bytes;
    bytes.reserve(bf_format::kAssetHeaderSize + payload.size());
    for (int i=0;i<4;++i) bytes.push_back(static_cast<std::uint8_t>(magic[i]));
    Put(bytes, version, 2);
    Put(bytes, field, 2);
    Put(bytes, bf_format::Crc64(payload), 8);
    bytes.insert(bytes.end(),payload.begin(),payload.end());
    return bytes;
}
// 以二进制模式覆盖目标，关闭后检查流状态，确保缓冲数据最终写入时发生的错误也会报告。
void WriteBinary(const std::filesystem::path& path,const Bytes& bytes) {
    std::ofstream file(path,std::ios::binary|std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) throw std::runtime_error("cannot write "+path.string());
}
} // namespace bf::baker
