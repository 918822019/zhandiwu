#pragma once
// Host-side file and control-plane helpers. No OS or HTTP dependency enters sim_core.
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <cstdio>

namespace room {
// 模拟核心接收内存里的地图和动画字节。文件路径、打开失败和大小限制都在宿主这一层处理。
inline std::vector<std::byte> ReadBytes(std::string_view path) {
    if (path.empty()) return {};
    std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0 || in.tellg() > 16*1024*1024)
        throw std::runtime_error("Invalid asset: " + std::string(path));
    std::vector<std::byte> bytes(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size()))
        throw std::runtime_error("Asset read failed");
    return bytes;
}
// 把字符串包装成这个 HTTP 接口可用的 JSON 字符串。双引号、反斜杠要加转义；这里直接拒绝控制字符，避免写出不合法的请求体。
inline std::string Quote(std::string_view value) {
    std::string out = "\"";
    for (char c : value) {
        if (c == '"' || c == '\\') out += '\\';
        if (static_cast<unsigned char>(c) < 32) throw std::runtime_error("Invalid JSON string");
        out += c;
    }
    return out + '"';
}
// 这里只提取项目约定的简单 JSON 字段，字符串里不能含转义。返回的是原文的一段视图，原字符串销毁后不能再用。
inline std::string_view Field(std::string_view json, std::string_view key) {
    size_t pos = json.find(Quote(key));
    if (pos == json.npos) throw std::runtime_error("Missing JSON field: " + std::string(key));
    pos = json.find(':', pos + key.size()+2);
    if (pos == json.npos) throw std::runtime_error("Invalid JSON field");
    json.remove_prefix(pos+1);
    pos = json.find_first_not_of(" \t\r\n");
    if (pos == json.npos) throw std::runtime_error("Empty JSON field");
    json.remove_prefix(pos);
    if (json.front() == '"') {
        json.remove_prefix(1);
        pos = json.find('"');
        if (pos == json.npos || json.substr(0,pos).find('\\') != json.npos)
            throw std::runtime_error("Invalid JSON value");
    } else pos = json.find_first_of(",} \r\n\t");
    return json.substr(0,pos);
}
// 端口用十进制，令牌和地图校验值可用十六进制。只有解析器正好走到字段末尾才接受结果，不能把带额外文字的字段截成有效数字。
template<class T> T Number(std::string_view v, int base = 10) {
    T out{};
    const auto parsed = std::from_chars(v.data(),v.data()+v.size(),out,base);
    if (v.empty() || parsed.ec != std::errc{} || parsed.ptr != v.data()+v.size())
        throw std::runtime_error("Invalid numeric field");
    return out;
}
// 把 64 位值写为补足 16 位的十六进制文本，让 JSON 往返时不必用浮点数承载较大的整数。
inline std::string Hex(uint64_t value) {
    char bytes[17];
    std::snprintf(bytes,sizeof(bytes),"%016llx",static_cast<unsigned long long>(value));
    return bytes;
}

std::string Http(std::string_view url, std::string_view verb,
                 const std::string& body = {}, std::string_view token = {});
}
