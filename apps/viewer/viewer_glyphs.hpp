#pragma once

#include "viewer_content.hpp"
#include <raylib.h>

namespace viewer_ui {

// 根据目录和语言模式按需装载字形并构建 Raylib 中文字体。
// 自动验收模式下跳过常用汉字全表，仅加载菜单与 HUD 实际用到的固定字符集。
Font LoadHudFont(const ViewerContent& content, bool interactive = true);

} // namespace viewer_ui
