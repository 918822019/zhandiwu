#pragma once
#include <filesystem>
#include <iosfwd>

namespace bf::baker {
struct PackOptions {
    bool with_anim = false;
    bool minify_json = false;
    // 不需要统计时保持空指针。表格只发给调用方，不写入资源。
    std::ostream* stats = nullptr;
};
// 按各个 index.json 的顺序读取源文件。旧地图只用来核对兼容性，写入清单的都是相对路径。
// 空目录会自动补齐七动作包。已有动画只在调用方明确要求时才重新生成。
void PackContent(const std::filesystem::path& content, const std::filesystem::path& out,
                 const PackOptions& options = {});
} // namespace bf::baker
