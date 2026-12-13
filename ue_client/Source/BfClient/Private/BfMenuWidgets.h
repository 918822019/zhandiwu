// 这里集中声明四个菜单页面共用的控件。各页用同一套函数显示双语文字、创建按钮和排列内容。
#pragma once

#include "SBfGameMenuOverlay.h"
#include "BfLanguage.h"
#include "BfSlateStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include <initializer_list>

struct FBfMapEntry;
struct FBfModeEntry;

// 每条固定文案都把中英文放在同一行，避免忘记翻译其中一种。
// TEXT 把字面量转换成 UE 使用的字符类型，Current() 在显示时再决定选哪一句。
#define BF_MENU(Zh, En) FBfMenuText(TEXT(Zh), TEXT(En))

// 四页分别编译，公共样式与控件只在 BfMenuWidgets.cpp 实现一次，页面间不互相包含。
namespace BfMenuWidgets
{
    // 短标签按文字本身的宽度排版，长说明用下面的段落控件，宽度不够时会自动换行。
    TSharedRef<STextBlock> Label(const FBfMenuText& Caption, int32 Size = 12,
                                FSlateColor Color = BfSlateStyle::White, const TCHAR* Typeface = TEXT("Regular"));
    TSharedRef<STextBlock> Paragraph(const FBfMenuText& Caption, int32 Size, FSlateColor Color);
    // 创建按钮时先记下要做的事，等玩家点击时才调用传入的函数。
    TSharedRef<SButton> Action(const FBfMenuText& Title, TFunction<void()> Callback,
                               const FButtonStyle& Style = BfSlateStyle::GhostButton());
    // 把控件追加到竖排列表末尾，最后一个参数控制这一行下方的留白。
    void Row(SVerticalBox& Box, TSharedRef<SWidget> Child, float Bottom = 10);
    TSharedRef<SWidget> PageTitle(const FBfMenuText& Title);
    TSharedRef<SWidget> CardTitle(const FBfMenuText& Title);
    void Section(SVerticalBox& Box, const FBfMenuText& Title);
    TSharedRef<SWidget> GlassCard(TSharedRef<SWidget> Content);
    TSharedRef<SWidget> TwoColumns(TSharedRef<SWidget> Left, TSharedRef<SWidget> Right);
    TSharedRef<SWidget> Pill(TSharedRef<SWidget> Content);
    TSharedRef<SWidget> NamedControl(const FBfMenuText& Name, TSharedRef<SWidget> Control);
    TSharedRef<SWidget> Rule();
    // 只有内嵌列表滚到边界时才把滚轮事件交还给外层页面。
    TSharedRef<SWidget> Scroll(TSharedRef<SWidget> Content, bool bNested = false);
    // 侧栏和对局页都显示当前战场，排队选中的下一张地图不会提前改变标题。
    const FBfMapEntry& CurrentMenuMap(const ABfRenderDirectorActor* Director);
    const FBfModeEntry& CurrentMenuMode(const ABfRenderDirectorActor* Director);
    // 对局和房间列表统一显示已本地化的地图名与模式名。
    FBfMenuText MapAndMode(const FString& MapName, const FString& MapCrc, const FString& ModeId);
    // 按目录数量显示能用的数字键。用 FString 持有计算出来的文字，防止临时字符串提前释放。
    FString WeaponKeys();

    // 每项把按键名和双语说明放在一起。换行时两者一起移动，方便玩家对照。
    struct FBinding
    {
        FString Key;
        FBfMenuText Meaning;
    };
    TSharedRef<SWidget> KeyBindings(std::initializer_list<FBinding> Bindings);
}
