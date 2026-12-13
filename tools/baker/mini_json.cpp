#include "mini_json.hpp"
#include <charconv>
#include <cmath>
#include <fstream>
#include <iterator>
#include <type_traits>

namespace bf::baker::json {
const Value& Value::at(std::string_view key) const {
    const auto& obj = as<Object>("object");
    auto found = obj.find(key);
    if (found == obj.end()) throw std::invalid_argument("missing JSON field " + std::string(key));
    return found->second;
}

double Value::number(std::string_view field) const {
    if (const auto* i = std::get_if<std::int64_t>(&data)) return static_cast<double>(*i);
    return as<double>(field);
}

namespace {
// \u 后面写的是字符编号，文件里实际保存的是 UTF-8 字节。汉字通常需要三个字节。
void AppendUtf8(std::string& out, unsigned code) {
    if (code <= 0x7f) {
        out += static_cast<char>(code);
        return;
    }
    unsigned extra = code <= 0x7ff ? 1 : code <= 0xffff ? 2 : 3;
    unsigned prefix = extra == 1 ? 0xc0 : extra == 2 ? 0xe0 : 0xf0;
    out += static_cast<char>(prefix | (code >> (6 * extra)));
    while (extra) out += static_cast<char>(0x80 | ((code >> (6 * --extra)) & 63));
}

// 只移动游标 pos。每读一个对象或数组，就递归读取其中的各个值，最多允许嵌套 64 层。
class Parser {
    std::string_view src;
    std::size_t pos = 0;

    [[noreturn]] void fail(const char* reason) const {
        throw std::invalid_argument("JSON byte " + std::to_string(pos) + ": " + reason);
    }
    char peek() const { return pos < src.size() ? src[pos] : '\0'; }
    bool take(char c) {
        if (peek() != c) return false;
        ++pos;
        return true;
    }
    void space() {
        while (take(' ') || take('\n') || take('\r') || take('\t')) {}
    }
    unsigned hex4() {
        unsigned n = 0;
        for (int i = 0; i < 4; ++i) {
            char c = peek();
            n *= 16;
            if ('0' <= c && c <= '9') n += c - '0';
            else if ('a' <= c && c <= 'f') n += c - 'a' + 10;
            else if ('A' <= c && c <= 'F') n += c - 'A' + 10;
            else fail("expected four hex digits");
            ++pos;
        }
        return n;
    }

    // UTF-16 把部分字符拆成高低两段。两段必须成对出现，才能还原出有效的字符编号。
    unsigned escapedCode() {
        unsigned code = hex4();
        if (code >= 0xd800 && code <= 0xdbff) {
            if (!take('\\') || !take('u')) fail("missing low surrogate");
            unsigned low = hex4();
            if (low < 0xdc00 || low > 0xdfff) fail("bad low surrogate");
            code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
        } else if (code >= 0xdc00 && code <= 0xdfff) fail("unpaired low surrogate");
        return code;
    }

    // 直接写在文件里的中文也要检查，拒绝缺字节、过长编码、代理项以及超出 Unicode 的值。
    void rawUtf8(unsigned char first) {
        if (first < 0xc2 || first > 0xf4) fail("bad UTF-8 lead byte");
        unsigned count = first < 0xe0 ? 1 : first < 0xf0 ? 2 : 3;
        unsigned code = first & (0x3f >> count);
        for (unsigned i = 0; i < count; ++i) {
            auto c = static_cast<unsigned char>(peek());
            if ((c & 0xc0) != 0x80) fail("bad UTF-8 continuation");
            ++pos;
            code = (code << 6) | (c & 63);
        }
        if ((count == 2 && code < 0x800) || (count == 3 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) fail("bad UTF-8 code point");
    }

    std::string string() {
        if (!take('"')) fail("expected string");
        std::string result;
        while (!take('"')) {
            if (pos == src.size()) fail("unterminated string");
            auto start = pos;
            auto c = static_cast<unsigned char>(src[pos++]);
            if (c < 32) fail("unescaped control character");
            if (c != '\\') {
                if (c >= 128) rawUtf8(c);
                result += src.substr(start, pos - start);
                continue;
            }
            if (pos == src.size()) fail("unfinished escape");
            switch (char esc = src[pos++]) {
                case '"': case '\\': case '/': result += esc; break;
                case 'b': result += '\b'; break;
                case 'f': result += '\f'; break;
                case 'n': result += '\n'; break;
                case 'r': result += '\r'; break;
                case 't': result += '\t'; break;
                case 'u': AppendUtf8(result, escapedCode()); break;
                default: fail("unknown escape");
            }
        }
        return result;
    }

    void digits() {
        auto start = pos;
        while (peek() >= '0' && peek() <= '9') ++pos;
        if (start == pos) fail("expected digit");
    }

    // 先按 JSON 语法划出完整数字，再转换。整数单独保存，避免把 2.5 截断成编号 2。
    Value number() {
        auto begin = src.data() + pos;
        take('-');
        if (!take('0')) digits();
        bool real = take('.');
        if (real) digits();
        if (take('e') || take('E')) {
            if (!take('+')) take('-');
            digits();
            real = true;
        }
        auto end = src.data() + pos;
        if (!real) {
            std::int64_t i;
            if (std::from_chars(begin, end, i).ec == std::errc{}) return i;
        }
        double d;
        auto parsed = std::from_chars(begin, end, d);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !std::isfinite(d)) fail("bad number");
        return d;
    }

    Value value(unsigned depth) {
        if (depth > 64) fail("nesting too deep");
        space();
        if (take('{')) {
            Value::Object fields;
            space();
            if (!take('}')) {
                do {
                    space();
                    auto key = string();
                    space();
                    if (!take(':')) fail("expected colon");
                    if (!fields.emplace(key, value(depth + 1)).second) fail("duplicate key");
                    space();
                } while (take(','));
                if (!take('}')) fail("expected closing brace");
            }
            return fields;
        }
        if (take('[')) {
            Value::Array items;
            space();
            if (!take(']')) {
                do {
                    items.push_back(value(depth + 1));
                    space();
                } while (take(','));
                if (!take(']')) fail("expected closing bracket");
            }
            return items;
        }
        if (peek() == '"') return string();
        if (peek() == '-' || (peek() >= '0' && peek() <= '9')) return number();
        if (src.substr(pos, 4) == "true") { pos += 4; return true; }
        if (src.substr(pos, 5) == "false") { pos += 5; return false; }
        if (src.substr(pos, 4) == "null") { pos += 4; return {}; }
        fail("expected value");
    }

public:
    explicit Parser(std::string_view input) : src(input) {}
    void checkUtf8() {
        while (pos < src.size()) {
            const auto first = static_cast<unsigned char>(src[pos++]);
            if (first >= 128) rawUtf8(first);
        }
    }
    Value parse() {
        // 允许编辑器在文件最前面写入一次 UTF-8 签名。
        if (src.starts_with("\xef\xbb\xbf")) pos = 3;
        Value root = value(0);
        space();
        if (pos != src.size()) fail("trailing characters");
        return root;
    }
};

// 引号、反斜杠和控制字符需要转义，其他 UTF-8 字节原样保留，方便直接阅读中文。
void Quote(std::string& out, std::string_view s) {
    constexpr char hex[] = "0123456789abcdef";
    out += '"';
    for (unsigned char c : s) {
        if (c < 32) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            if (c == '"' || c == '\\') out += '\\';
            out += static_cast<char>(c);
        }
    }
    out += '"';
}

void Print(std::string& out, const Value& v, unsigned indent, bool minify) {
    std::visit([&](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, std::nullptr_t>) out += "null";
        else if constexpr (std::is_same_v<T, bool>) out += x ? "true" : "false";
        else if constexpr (std::is_same_v<T, std::string>) Quote(out, x);
        else if constexpr (std::is_same_v<T, std::int64_t>) out += std::to_string(x);
        else if constexpr (std::is_same_v<T, double>) {
            if (!std::isfinite(x)) throw std::invalid_argument("cannot print nonfinite number");
            char buf[64];
            auto result = std::to_chars(buf, buf + sizeof(buf), x, std::chars_format::general);
            if (result.ec != std::errc{}) throw std::runtime_error("cannot print number");
            std::string_view digits(buf, result.ptr);
            out += digits;
            if (digits.find_first_of(".eE") == std::string_view::npos) out += ".0";
        } else {
            // 数组中的坐标写在同一行，对象中的字段分行缩进。
            constexpr bool object = std::is_same_v<T, Value::Object>;
            out += object ? '{' : '[';
            bool first = true;
            for (const auto& item : x) {
                if (!first) out += (object || minify) ? "," : ", ";
                first = false;
                if constexpr (object) {
                    if (!minify) {
                        out += '\n';
                        out.append(indent + 2, ' ');
                    }
                    Quote(out, item.first);
                    out += minify ? ":" : ": ";
                    Print(out, item.second, indent + 2, minify);
                } else Print(out, item, indent, minify);
            }
            if constexpr (object) {
                if (!minify && !x.empty()) {
                    out += '\n';
                    out.append(indent, ' ');
                }
            }
            out += object ? '}' : ']';
        }
    }, v.data);
}
} // namespace

Value Parse(std::string_view input) { return Parser(input).parse(); }
void CheckUtf8(std::string_view text) { Parser(text).checkUtf8(); }

Value Read(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + file.string());
    std::string input(std::istreambuf_iterator<char>{in}, {});
    try {
        return Parse(input);
    } catch (const std::invalid_argument& e) {
        throw std::invalid_argument(file.string() + ": " + e.what());
    }
}

std::string Dump(const Value& value, bool minify) {
    std::string out;
    Print(out, value, 0, minify);
    if (!minify) out += '\n';
    return out;
}
} // namespace bf::baker::json
