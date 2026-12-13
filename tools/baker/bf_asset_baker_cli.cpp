#include "simmap_writer.hpp"
#include "simanim_writer.hpp"
#include "content_packer.hpp"
#include <iostream>
#include <string_view>

namespace {
// 每个选项只接受一次。路径缺失、重复选项和拼写错误都在打开文件前报告。
struct ContentCommand {
    std::filesystem::path source, out;
    bf::baker::PackOptions options;

    bool parse(int argc, char** argv) {
        for (int i = 1; i < argc; ++i) {
            const std::string_view arg = argv[i];
            if (arg == "--content" || arg == "--out") {
                auto& path = arg == "--content" ? source : out;
                if (!path.empty() || ++i == argc || !*argv[i] || std::string_view(argv[i]).starts_with("--"))
                    return false;
                path = argv[i];
            } else if (arg == "--with-anim" && !options.with_anim) {
                options.with_anim = true;
            } else if (arg == "--stats" && !options.stats) {
                options.stats = &std::cout;
            } else if (arg == "--minify-json" && !options.minify_json) {
                options.minify_json = true;
            } else {
                return false;
            }
        }
        return !source.empty() && !out.empty();
    }
};
} // namespace

// 这个命令行入口让没有安装 UE 的开发者也能生成测试资源。输入是用 UE 坐标写的文本场景；动画姿势由 MakeTacticalSource 生成。
// 输出目录中，.simmap 供碰撞读取，.simanim 供姿态采样，配套的 JSON 方便人工检查几何与标记。
// argv[0] 是程序路径，后面才是场景和输出目录。参数数量错误返回 2，读取、校验或写入失败返回 1。
int main(int argc, char** argv) {
    try {
        // 先识别内容包参数。缺少 --out 时直接报用法错误，不能误入会重写旧资产的场景导出分支。
        const auto option = [](std::string_view word) { return word.starts_with("--"); };
        ContentCommand command;
        if (command.parse(argc, argv)) {
            bf::baker::PackContent(command.source, command.out, command.options);
            std::cout << "Baked SMAP v2 maps, SWEP v1 and catalogs in " << command.out.string() << '\n';
            return 0;
        }
        if (argc != 3 || option(argv[1]) || option(argv[2])) {
            std::cerr << "Usage: bf_asset_baker <UE scene .scene> <output directory>\n"
                      << "       bf_asset_baker --content <content_dir> --out <cooked_dir> [--with-anim] [--stats] [--minify-json]\n"
                      << "Example from repository root (Windows Release):\n"
                      << "  ./build_m5/Release/bf_asset_baker.exe tools/baker/assets/rotterdam_greybox.scene build_m5/preview\n"
                      << "  ./build_m5/Release/bf_asset_baker.exe --content content --out build_m5/staged_cooked --stats\n"
                      << "--stats prints map sizes, counts, binary bytes and time. --minify-json omits formatting whitespace.\n"
                      << "Content mode preserves existing animations unless --with-anim refreshes bf_tactical.simanim.\n";
            return 2;
        }
        // LoadScene 读完后场景已经是米制。动画仍是 UE 厘米，要到 EncodeSimAnim 才逐帧转换。
        const auto scene = bf::baker::LoadScene(argv[1]);
        const auto anim = bf::baker::MakeTacticalSource();
        const std::filesystem::path out = argv[2];
        // 一次导出同时保留七动作和兼容五动作两种动画文件。输出名称固定，再次运行会更新同一目录里的同名资源。
        std::filesystem::create_directories(out);
        bf::baker::WriteSimMap(scene, out / "rotterdam_greybox.simmap", out / "rotterdam_greybox.json");
        bf::baker::WriteSimAnim(anim, out / "bf_tactical.simanim");
        bf::baker::WriteSimAnim(anim, out / "bf_tactical_legacy.simanim", true);

        // 四个文件都写成功后再显示结果，给出可从仓库根目录执行的独立校验命令。
        std::cout << "Baked " << scene.statics.size() << " static primitives, " << scene.buildings.size()
                  << " buildings, 7 tactical actions and legacy 5-action SANM\n"
                  << "Output: " << out.generic_string() << "\n"
                  << "  Map      rotterdam_greybox.simmap + rotterdam_greybox.json\n"
                  << "  Poses    bf_tactical.simanim + bf_tactical_legacy.simanim\n"
                  << "Verify from repository root:\n"
                  << "  python tools/baker/validate_cooked_assets.py \"" << out.generic_string() << "\"\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Bake failed: " << e.what() << '\n';
        return 1;
    }
}
