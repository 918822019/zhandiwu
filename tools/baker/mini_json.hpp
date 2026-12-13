#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace bf::baker::json {
// 一个值只保存一种类型。例如 true、1 和 "1" 各有自己的类型，读配置时不会互相代替。
struct Value {
    // 数组按位置取值，对象按字段名取值。两者的成员都可以再嵌套数组或对象。
    using Array = std::vector<Value>;
    using Object = std::map<std::string, Value, std::less<>>;
    std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> data;

    Value() : data(nullptr) {}
    Value(bool v) : data(v) {}
    Value(int v) : data(std::int64_t(v)) {}
    Value(std::int64_t v) : data(v) {}
    Value(double v) : data(v) {}
    Value(const char* v) : data(std::string(v)) {}
    Value(std::string v) : data(std::move(v)) {}
    Value(Array v) : data(std::move(v)) {}
    Value(Object v) : data(std::move(v)) {}

    // 出错时带上字段名，方便从源文件找到需要改的地方。
    template<class T> const T& as(std::string_view field) const {
        if (const auto* v = std::get_if<T>(&data)) return *v;
        throw std::invalid_argument("wrong JSON type for " + std::string(field));
    }
    // 按名字查找必填字段。字段缺失时会报错，方便区分“没写”和“写了空值”。
    const Value& at(std::string_view key) const;
    // 整数和小数都能读成浮点数，但带引号的数字仍是字符串。
    double number(std::string_view field) const;
};

// 已有一段 JSON 文本时用 Parse。只有文件路径时用 Read，解析出错时还能看到文件名。
Value Parse(std::string_view input);
Value Read(const std::filesystem::path& file);
// 场景名来自 .scene 裸文本，单独验证编码即可，不必重新解析整份地图 JSON。
void CheckUtf8(std::string_view text);
// 对象按键名排序。相同内容每次生成的文本顺序、换行和数字写法都相同。
// 紧凑模式只省略排版用的空白，字符串里的空格和转义字符仍然保留。
std::string Dump(const Value& value, bool minify = false);
} // namespace bf::baker::json
