#pragma once

#include "CoreMinimal.h"
#include "Fonts/SlateFontInfo.h"

// 本地菜单（Slate 控件）和战斗画面上的文字（HUD）在游戏线程共用一个语言开关。
// 它只决定玩家看到哪种文字，不会改编辑器语言或发给大厅服务器的数据。
namespace BfLanguage
{
    bool IsChinese();
    // 这里只更新内存中的开关。保存到磁盘由 Pawn 的 SetChinese 负责。
    void SetChinese(bool bChinese);
    // 直接选中调用者传来的一个字符串，HUD 每帧画字时也不用拼接两份文本。
    inline const TCHAR* Text(const TCHAR* Chinese, const TCHAR* English)
    {
        return IsChinese() ? Chinese : English;
    }
    // Typeface 是字形名称（例如 Bold 表示粗体）。测量文字宽度和真正落笔要用同一份字体信息。
    FSlateFontInfo Font(const TCHAR* Typeface, int32 Size);
}
