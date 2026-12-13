#include "BfLanguage.h"

#include "Engine/Font.h"
#include "Fonts/CompositeFont.h"
#include "Misc/Paths.h"
#include "Styling/CoreStyle.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

namespace
{
    bool bUseChinese = true;

    // FCompositeFont 像一张查找表，告诉引擎遇到某个字该去哪个字体文件找笔画。
    // Slate 能直接使用这张表。这里的 HUD 还要经过 UCanvas（每帧画字的画布），
    // 这条绘制路径需要能从字体信息里取到 UFont。只传表时可能量得出宽度，
    // 但画布找不到字体对象，连英文和数字也会消失。因此把表放进 UFont 内部。
    UFont* MakeGameFont()
    {
        // Transient 表示只在运行期间存在，不保存为项目资源。RootSet 是垃圾回收器
        // 始终保留的对象集合。下面的普通 C++ 静态指针本身不能让 UE 知道字体还在使用。
        UFont* GameFont = NewObject<UFont>(GetTransientPackage(), NAME_None, RF_Transient | RF_MarkAsRootSet);
        // Runtime 让引擎按需生成用到的字形，切换语言时也可以继续使用同一个字体对象。
        GameFont->FontCacheType = EFontCacheType::Runtime;
        GameFont->RuntimeFontSource = ERuntimeFontSource::Asset;
        FCompositeFont& Font = GameFont->GetMutableInternalCompositeFont();
        const FString Dir = FPaths::EngineContentDir() / TEXT("Slate/Fonts");
        const auto AddFace = [&Dir](FTypeface& Family, const TCHAR* Weight, const TCHAR* File)
        {
            Family.AppendFont(FName(Weight), Dir / File, EFontHinting::Default, EFontLoadingPolicy::LazyLoad);
        };
        AddFace(Font.DefaultTypeface, TEXT("Regular"), TEXT("Roboto-Regular.ttf"));
        AddFace(Font.DefaultTypeface, TEXT("Bold"), TEXT("Roboto-Bold.ttf"));
        AddFace(Font.DefaultTypeface, TEXT("Condensed"), TEXT("Roboto-BoldCondensed.ttf"));
        AddFace(Font.DefaultTypeface, TEXT("Medium"), TEXT("Roboto-Medium.ttf"));
        AddFace(Font.DefaultTypeface, TEXT("Light"), TEXT("Roboto-Light.ttf"));
        // Roboto 负责拉丁字母和数字。遇到汉字及全角标点时改查 DroidSansFallback。
        // 五种名称都要登记，否则例如粗体标题可能有字，而细体提示却找不到对应字形。
        FCompositeSubFont& Han = Font.SubTypefaces.AddDefaulted_GetRef();
        Han.CharacterRanges.Emplace(0x2E80, 0xA000);
        Han.CharacterRanges.Emplace(0xF900, 0xFB00);
        Han.CharacterRanges.Emplace(0xFF00, 0xFFF0);
        for (const TCHAR* Weight : {TEXT("Regular"), TEXT("Bold"), TEXT("Condensed"), TEXT("Medium"), TEXT("Light")})
            AddFace(Han.Typeface, Weight, TEXT("DroidSansFallback.ttf"));
        return GameFont;
    }
}

bool BfLanguage::IsChinese()
{
    return bUseChinese;
}

void BfLanguage::SetChinese(bool bChinese)
{
    bUseChinese = bChinese;
}

FSlateFontInfo BfLanguage::Font(const TCHAR* Typeface, int32 Size)
{
    // 编辑器启动很早时可能已经在询问样式，此时还不能创建 UObject。
    // 先借用引擎的默认字体，到对象系统就绪后才会走到下面的一次性初始化。
    if (GIsInitialLoad || !UObjectInitialized() || !GetTransientPackage())
        return FCoreStyle::GetDefaultFontStyle(FName(Typeface), float(Size));

    static UFont* const GameFont = MakeGameFont();
    return FSlateFontInfo(GameFont, float(Size), FName(Typeface));
}
