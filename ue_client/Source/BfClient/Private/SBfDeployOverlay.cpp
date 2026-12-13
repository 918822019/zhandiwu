#include "SBfDeployOverlay.h"

#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfLanguage.h"
#include "BfMenuWidgets.h"
#include "BfRenderDirectorActor.h"
#include "BfSlateStyle.h"
#include "BfTacticalHUD.h"
#include "GameFramework/PlayerController.h"
#include "SBfDeployMapWidget.h"
#include "Widgets/Colors/SComplexGradient.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SDPIScaler.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/Notifications/SProgressBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/STextBlock.h"

using namespace BfSlateStyle;
using namespace BfMenuWidgets;
using bf::shell::BfFrame;

namespace
{
    // 地图与横幅使用同一抹猩红。小号红字则借用菜单里提亮的 Red，压在深色底上更清晰。
    const FLinearColor Crimson = FLinearColor::FromSRGBColor(FColor(0xE8, 0x45, 0x3C));
    const FLinearColor Ink(.005f, .016f, .025f);

    // 据点按 1～6 依次命名，不让第七个旗点和预留的队友编号冲突。
    FString SpawnName(uint8 Id)
    {
        if (Id == 0) return BfLanguage::Text(TEXT("大本营"), TEXT("HQ"));
        if (Id == SBfDeployMapWidget::SquadId) return BfLanguage::Text(TEXT("小队队友"), TEXT("Squadmate"));
        if (Id > SBfDeployMapWidget::MaxDeployFlags) return TEXT("-");
        return FString(BfLanguage::Text(TEXT("据点 "), TEXT("Point "))) + FString::Chr(TCHAR('A' + Id - 1));
    }

    const TCHAR* WeaponName(uint8 Id)
    {
        const auto* Entry = BfContentCatalog::FindWeapon(Id);
        return Entry ? Entry->Name() : TEXT("-");
    }

    // 菜单中途也能切图。每次显示时询问当前导演，避免沿用上一局的标题和总票数。
    const FBfMapEntry& DeployMap(const ABfFirstPersonPawn* Pawn)
    {
        const auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
        return BfContentCatalog::MapOrDefault(Director ? Director->GetCurrentMapId() : BfContentCatalog::GetDefaultMapId());
    }

    // 同一张图可使用不同规则。优先取本局选中的模式，尚未进入对局时才用地图默认值。
    const FBfModeEntry& DeployMode(const ABfFirstPersonPawn* Pawn)
    {
        const auto* Director = Pawn ? Pawn->GetDirector() : nullptr;
        return BfContentCatalog::GetMode(Director ? Director->GetCurrentModeId() : DeployMap(Pawn).DefaultMode);
    }

    FLinearColor StatusTint(EBfSpawnStatus Status)
    {
        switch (Status)
        {
        case EBfSpawnStatus::Available: return Blue;
        case EBfSpawnStatus::Contested: return Amber;
        case EBfSpawnStatus::Enemy: return Red;
        default: return Muted;
        }
    }

    const TCHAR* StatusText(EBfSpawnStatus Status)
    {
        switch (Status)
        {
        case EBfSpawnStatus::Available: return BfLanguage::Text(TEXT("可部署"), TEXT("Available"));
        case EBfSpawnStatus::Contested: return BfLanguage::Text(TEXT("激烈争夺"), TEXT("Contested"));
        case EBfSpawnStatus::Enemy: return BfLanguage::Text(TEXT("敌方控制"), TEXT("Enemy held"));
        case EBfSpawnStatus::Neutral: return BfLanguage::Text(TEXT("中立"), TEXT("Neutral"));
        default: return BfLanguage::Text(TEXT("不可用"), TEXT("Unavailable"));
        }
    }

    TSharedRef<SWidget> Heading(const FBfMenuText& Text, FLinearColor Accent)
    {
        return SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 9, 0)
            [ SNew(SBox).WidthOverride(3).HeightOverride(17)[SNew(SImage).Image(Solid()).ColorAndOpacity(Accent)] ]
            + SHorizontalBox::Slot().AutoWidth()[Label(Text, 14, White, TEXT("Bold"))];
    }

    // 进度条共用外观，读数由调用处提供。血量、票数和倒计时都先折算成 0 到 1。
    template<typename ReadFraction>
    TSharedRef<SWidget> Meter(FLinearColor Tint, ReadFraction Read)
    {
        return SNew(SBox).HeightOverride(5)
        [
            SNew(SProgressBar).Style(&FrostBarStyle()).BorderPadding(FVector2D::ZeroVector)
            .FillColorAndOpacity(Tint).Percent_Lambda([Read]() -> TOptional<float> {
                return FMath::Clamp(Read(), 0.f, 1.f);
            })
        ];
    }

    TSharedRef<SWidget> Panel(TSharedRef<SWidget> Content)
    {
        return SNew(SBorder).BorderImage(Card()).Padding(16, 14)[Content];
    }
}

const BfFrame* SBfDeployOverlay::Frame() const
{
    const auto* Director = Pawn.IsValid() ? Pawn->GetDirector() : nullptr;
    return Director && Director->GetFrame().has_hud ? &Director->GetFrame() : nullptr;
}

void SBfDeployOverlay::Construct(const FArguments& Args)
{
    Pawn = Args._Pawn;
    // Pawn 统一控制整层显隐和键盘焦点。此处仅在两页间切换，不抢 ESC 菜单的鼠标。
    // 按较短的一边缩放，宽屏多出来的宽度交给地图，窄屏仍能同时看到两侧按钮。
    ChildSlot
    [
        SNew(SDPIScaler).DPIScale_Lambda([this] {
            const FVector2D Size = GetCachedGeometry().GetLocalSize();
            return Size.X > 0 && Size.Y > 0 ? float(FMath::Min(Size.X / 1280., Size.Y / 720.)) : 1.f;
        })
        [
            SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] {
                return Pawn.IsValid() && Pawn->GetDeployPhase() == EBfDeployPhase::Overview ? 1 : 0;
            })
            + SWidgetSwitcher::Slot()[BuildKillcam()]
            + SWidgetSwitcher::Slot()[BuildOverview()]
        ]
    ];
}

// 复盘显示倒下那一刻的快照，之后敌人回血、换位不会改写当时的数据。
TSharedRef<SWidget> SBfDeployOverlay::Identity()
{
    return SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [
            SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 16)).ColorAndOpacity(White)
            .Text_Lambda([this] {
                if (!Pawn.IsValid()) return FText::GetEmpty();
                const auto& R = Pawn->GetKillerRecap();
                if (R.bVoluntary) return BF_MENU("主动重新部署", "Voluntary redeploy").Current();
                if (R.KillerSlot == INDEX_NONE) return BF_MENU("你已阵亡", "Eliminated").Current();
                const TCHAR* Side = R.bFriendly ? BfLanguage::Text(TEXT("友军"), TEXT("Ally"))
                                              : BfLanguage::Text(TEXT("敌军"), TEXT("Enemy"));
                return FText::FromString(FString::Printf(TEXT("%s %02d"), Side, R.KillerSlot));
            })
        ]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            SNew(SBorder).BorderImage(Capsule()).Padding(8, 4)
            .Visibility_Lambda([this] {
                return Pawn.IsValid() && Pawn->GetKillerRecap().KillerSlot != INDEX_NONE
                    ? EVisibility::Visible : EVisibility::Collapsed;
            })
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 11)).ColorAndOpacity(Red)
                .Text_Lambda([this] {
                    if (!Pawn.IsValid()) return FText::GetEmpty();
                    const auto& R = Pawn->GetKillerRecap();
                    const TCHAR* Hit = R.HitZone == 1 ? BfLanguage::Text(TEXT("爆头"), TEXT("Headshot"))
                        : R.HitZone == 2 ? BfLanguage::Text(TEXT("躯干"), TEXT("Torso"))
                        : R.HitZone == 3 ? BfLanguage::Text(TEXT("四肢"), TEXT("Limb"))
                        : BfLanguage::Text(TEXT("环境"), TEXT("World"));
                    return FText::FromString(FString::Printf(TEXT("%s  ·  %.0f %s"), Hit, R.DistanceMeters,
                        BfLanguage::Text(TEXT("米"), TEXT("m"))));
                })
            ]
        ];
}

// 主动离场或缺少击杀事件时没有击杀者，改为展示当前配装，避免用零血量误导玩家。
TSharedRef<SWidget> SBfDeployOverlay::KillerHealth()
{
    return SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] {
        return Pawn.IsValid() && Pawn->GetKillerRecap().KillerSlot != INDEX_NONE ? 0 : 1;
    })
    + SWidgetSwitcher::Slot()
    [
        SNew(SVerticalBox)
        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [ Label(BF_MENU("击杀者剩余生命", "Killer health"), 11, Muted) ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 14)).ColorAndOpacity(White)
                .Text_Lambda([this] {
                    return Pawn.IsValid() ? FText::AsNumber(int32(Pawn->GetKillerRecap().KillerHealth)) : FText::GetEmpty();
                })
            ]
        ]
        + SVerticalBox::Slot().AutoHeight()
        [ Meter(Crimson, [this] { return Pawn.IsValid() ? Pawn->GetKillerRecap().KillerHealth * .01f : 0.f; }) ]
    ]
    + SWidgetSwitcher::Slot()
    [
        SNew(SVerticalBox)
        + SVerticalBox::Slot().AutoHeight()[Label(BF_MENU("当前配装", "Current loadout"), 10, Muted)]
        + SVerticalBox::Slot().AutoHeight().Padding(0, 3, 0, 0)
        [
            SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 13)).ColorAndOpacity(Blue)
            .Text_Lambda([this] {
                return Pawn.IsValid() ? FText::FromString(WeaponName(Pawn->GetSelectedDeployWeapon())) : FText::GetEmpty();
            })
        ]
    ];
}

TSharedRef<SWidget> SBfDeployOverlay::Cooldown()
{
    return SNew(SVerticalBox)
    + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 9)
    [
        SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 13)).ColorAndOpacity(White)
        .Text_Lambda([this] {
            if (!Pawn.IsValid()) return FText::GetEmpty();
            const uint16 Ticks = Pawn->GetRespawnTicks();
            if (Ticks == 0) return BF_MENU("部署就绪", "Ready to deploy").Current();
            // 核心每秒走 60 步。向上取整到十分之一秒，最后几步也不会提前显示 0.0。
            const float Seconds = ((Ticks + 5) / 6) * .1f;
            return FText::FromString(BfLanguage::IsChinese()
                ? FString::Printf(TEXT("部署准备中    %.1f 秒"), Seconds)
                : FString::Printf(TEXT("Preparing deployment    %.1f s"), Seconds));
        })
    ]
    + SVerticalBox::Slot().AutoHeight()
    [ Meter(Blue, [this] { return Pawn.IsValid() ? Pawn->GetDeployProgress() : 0.f; }) ];
}

// 两道渐变只染红屏幕边缘。中央留给实时镜头，底部集中显示复盘、倒计时和快捷键。
TSharedRef<SWidget> SBfDeployOverlay::BuildKillcam()
{
    const FLinearColor Edge(.36f, .009f, .004f, .54f);
    const TArray<FLinearColor> Vignette = {Edge, FLinearColor::Transparent, FLinearColor::Transparent, Edge};
    return SNew(SOverlay)
    + SOverlay::Slot()[SNew(SComplexGradient).Orientation(Orient_Horizontal).GradientColors(Vignette)]
    + SOverlay::Slot()[SNew(SComplexGradient).Orientation(Orient_Vertical).GradientColors(Vignette)]
    + SOverlay::Slot().HAlign(HAlign_Center).VAlign(VAlign_Bottom).Padding(0, 0, 0, 30)
    [
        SNew(SBox).WidthOverride(940)
        [
            SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [ SNew(SBox).HeightOverride(4)[SNew(SImage).Image(Solid()).ColorAndOpacity(Crimson)] ]
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(SBorder).BorderImage(Rail()).Padding(26, 17)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().FillWidth(1.2f).VAlign(VAlign_Center)
                    [
                        SNew(SVerticalBox)
                        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                        [ Label(BF_MENU("战斗复盘", "COMBAT REPORT"), 11, Red, TEXT("Bold")) ]
                        + SVerticalBox::Slot().AutoHeight()[Identity()]
                    ]
                    + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(44, 0)
                    [ KillerHealth() ]
                    + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)[Cooldown()]
                ]
            ]
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(SBorder).BorderImage(Capsule()).Padding(26, 11)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().FillWidth(1)
                    [
                        SNew(SBox).Visibility_Lambda([this] {
                            return Pawn.IsValid() && Pawn->CanTakeOverSquad() ? EVisibility::Visible : EVisibility::Collapsed;
                        })
                        [ Label(BF_MENU("[Q]  立即接管存活队友", "[Q]  TAKE OVER SQUADMATE"), 12, Green, TEXT("Bold")) ]
                    ]
                    + SHorizontalBox::Slot().AutoWidth()
                    [ Label(BF_MENU("[空格]  打开部署地图", "[SPACE]  OPEN DEPLOYMENT MAP"), 12, Blue, TEXT("Bold")) ]
                ]
            ]
        ]
    ];
}

// 总览读阵营的名称和强调色。战斗画面顶部的固定票数条由 HUD 单独绘制。
TSharedRef<SWidget> SBfDeployOverlay::BuildHeader()
{
    const auto Team = [this](int32 Side) {
        const auto Score = [this, Side]() -> int32 {
            const auto* F = Frame();
            return F ? F->hud.tickets[Side] : 0;
        };
        const FLinearColor Accent = FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Side).Accent);
        return SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 11)).ColorAndOpacity(Accent)
                    .Text_Lambda([Side] {
                        return FText::FromString(FString::Printf(TEXT("%s · %s"), BfContentCatalog::GetFaction(Side).Name(),
                            BfLanguage::Text(TEXT("兵力"), TEXT("TICKETS"))));
                    })
                ]
                + SHorizontalBox::Slot().AutoWidth()
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), 24)).ColorAndOpacity(White)
                    .Text_Lambda([Score] { return FText::AsNumber(Score()); })
                ]
            ]
            + SVerticalBox::Slot().AutoHeight()[Meter(Accent, [this, Score] {
                return float(Score()) / DeployMode(Pawn.Get()).StartingTickets;
            })];
    };

    const TSharedRef<SHorizontalBox> Flags = SNew(SHorizontalBox);
    // 控件只建一次，按本帧旗点数收起空余位置。切换地图时不用销毁整张总览。
    for (int32 Index = 0; Index < SIM_MAX_FLAGS; ++Index)
    {
        Flags->AddSlot().AutoWidth().Padding(4, 0)
        [
            SNew(SBox).WidthOverride(35).HeightOverride(35)
            .Visibility_Lambda([this, Index] {
                const auto* F = Frame();
                return F && Index < F->hud.flag_count ? EVisibility::Visible : EVisibility::Collapsed;
            })
            [
                SNew(SBorder).BorderImage(Solid()).Padding(0).HAlign(HAlign_Center).VAlign(VAlign_Center)
                .BorderBackgroundColor_Lambda([this, Index] {
                    const auto* F = Frame();
                    if (!F || Index >= F->hud.flag_count) return Muted;
                    const auto& Flag = F->hud.flags[Index];
                    if (Flag.occupants[0] && Flag.occupants[1]) return Amber;
                    return Flag.owner > 1 ? Muted : FLinearColor::FromSRGBColor(BfContentCatalog::GetFaction(Flag.owner).Accent);
                })
                [
                    SNew(STextBlock).Text(FText::FromString(FString::Chr(TCHAR('A' + Index))))
                    .Font(BfLanguage::Font(TEXT("Condensed"), 16)).ColorAndOpacity(Ink)
                ]
            ]
        ];
    }

    return SNew(SBorder).BorderImage(Rail()).Padding(22, 12)
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            SNew(SVerticalBox)
            + SVerticalBox::Slot().AutoHeight()
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10)).ColorAndOpacity(Blue)
                .Text_Lambda([this] {
                    const auto& Map = DeployMap(Pawn.Get());
                    const auto& Mode = DeployMode(Pawn.Get());
                    return FText::FromString(FString::Printf(TEXT("%s    /    %s"), Map.Name(), Mode.Name()));
                })
            ]
            + SVerticalBox::Slot().AutoHeight()[Label(BF_MENU("战术部署总览", "TACTICAL DEPLOYMENT"), 19, White, TEXT("Condensed"))]
        ]
        + SHorizontalBox::Slot().FillWidth(1).Padding(58, 0, 22, 0).VAlign(VAlign_Center)[Team(0)]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)[Flags]
        + SHorizontalBox::Slot().FillWidth(1).Padding(22, 0, 58, 0).VAlign(VAlign_Center)[Team(1)]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            SNew(SButton).ButtonStyle(&GhostButton()).IsFocusable(false).ContentPadding(FMargin(14, 9))
            .OnClicked_Lambda([this] {
                if (Pawn.IsValid()) Pawn->SetMenuOpen(true);
                return FReply::Handled();
            })
            [ Label(BF_MENU("[ESC]  菜单", "[ESC]  MENU"), 11, Muted, TEXT("Medium")) ]
        ]
    ];
}

// 左侧据点与右侧武器共用一套卡片。底层按钮处理点击，上层文字不拦截鼠标，
// 这样禁用时也能保留琥珀色和红色，便于分辨暂时无法部署的原因。
TSharedRef<SWidget> SBfDeployOverlay::Choice(uint8 Id, bool bWeapon)
{
    const auto Selected = [this, Id, bWeapon] {
        return Pawn.IsValid() && (bWeapon ? Pawn->GetSelectedDeployWeapon() : Pawn->GetSelectedSpawnPoint()) == Id;
    };
    const auto Status = [this, Id] {
        return Pawn.IsValid() ? Pawn->GetSpawnStatus(Id) : EBfSpawnStatus::Unavailable;
    };
    const auto Enabled = [this, Id, bWeapon, Status] {
        if (!bWeapon) return Status() == EBfSpawnStatus::Available;
        const auto* Director = Pawn.IsValid() ? Pawn->GetDirector() : nullptr;
        return Director && Id < Director->GetWeaponCount() && Id < 32;
    };
    return SNew(SOverlay)
        .Visibility_Lambda([this, Id, bWeapon] {
            if (bWeapon || Id == 0) return EVisibility::Visible;
            const auto* F = Frame();
            return F && Id <= F->hud.flag_count ? EVisibility::Visible : EVisibility::Collapsed;
        })
        + SOverlay::Slot()
        [
            SNew(SButton).ButtonStyle(&GhostButton()).IsFocusable(false).IsEnabled_Lambda(Enabled)
            .OnClicked_Lambda([this, Id, bWeapon] {
                if (Pawn.IsValid())
                {
                    if (bWeapon) Pawn->SelectDeployWeapon(Id);
                    else Pawn->SelectDeploySpawnPoint(Id);
                }
                return FReply::Handled();
            })
        ]
        + SOverlay::Slot().Padding(1)
        [
            SNew(SBorder).Visibility(EVisibility::HitTestInvisible).BorderImage(Solid()).Padding(0)
            .BorderBackgroundColor_Lambda([Selected] {
                return Selected() ? Blue.CopyWithNewOpacity(.19f) : FLinearColor::Transparent;
            })
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().AutoWidth()
                [
                    SNew(SBox).WidthOverride(3)
                    [ SNew(SImage).Image(Solid()).ColorAndOpacity_Lambda([Selected] {
                        return Selected() ? Blue : FLinearColor::Transparent;
                    }) ]
                ]
                + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(9, 0, 10, 0)
                [
                    SNew(SBox).WidthOverride(!bWeapon && Id == 0 ? 44 : 29).HeightOverride(25)
                    [
                        SNew(SBorder).BorderImage(Solid()).Padding(0).HAlign(HAlign_Center).VAlign(VAlign_Center)
                        .BorderBackgroundColor_Lambda([Selected] {
                            return Selected() ? Blue : Muted.CopyWithNewOpacity(.12f);
                        })
                        [
                            SNew(STextBlock).Font(BfLanguage::Font(TEXT("Condensed"), !bWeapon && Id == 0 ? 10 : 12))
                            .Text_Lambda([bWeapon, Id] {
                                if (bWeapon) return FText::AsNumber(Id + 1);
                                return Id == 0 ? BF_MENU("大本营", "HQ").Current()
                                               : FText::FromString(FString::Chr(TCHAR('A' + Id - 1)));
                            })
                            .ColorAndOpacity_Lambda([Selected] { return Selected() ? Ink : Muted; })
                        ]
                    ]
                ]
                + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 12)).AutoWrapText(true)
                    .Text_Lambda([bWeapon, Id] {
                        // 左边徽标已写“大本营”，旁边说明它的用途，避免重复同一个地名。
                        if (!bWeapon && Id == 0) return BF_MENU("后方出生点", "Base spawn").Current();
                        return bWeapon ? FText::FromString(WeaponName(Id)) : FText::FromString(SpawnName(Id));
                    })
                    .ColorAndOpacity_Lambda([Enabled] { return Enabled() ? White : Muted; })
                ]
                + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 9, 0)
                [
                    SNew(SBorder).BorderImage(Capsule()).Padding(7, 4)
                    .Visibility_Lambda([bWeapon, Selected] {
                        return !bWeapon || Selected() ? EVisibility::Visible : EVisibility::Collapsed;
                    })
                    [
                        SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10))
                        .Text_Lambda([bWeapon, Status] {
                            return bWeapon ? BF_MENU("已选", "Set").Current() : FText::FromString(StatusText(Status()));
                        })
                        .ColorAndOpacity_Lambda([bWeapon, Status] { return bWeapon ? Blue : StatusTint(Status()); })
                    ]
                ]
            ]
        ];
}

TSharedRef<SWidget> SBfDeployOverlay::BuildSpawns()
{
    const TSharedRef<SVerticalBox> List = SNew(SVerticalBox);
    Row(*List, Heading(BF_MENU("部署目标", "DEPLOYMENT POINT"), Blue), 6);
    // 除大本营外，部署指令最多再表示六个旗点。按钮随本局实际数量伸缩。
    for (uint8 Id = 0; Id <= SBfDeployMapWidget::MaxDeployFlags; ++Id)
        List->AddSlot().FillHeight(1).Padding(0, 3, 0, 0)[Choice(Id, false)];
    return Panel(List);
}

TSharedRef<SWidget> SBfDeployOverlay::BuildLoadout()
{
    const TSharedRef<SVerticalBox> List = SNew(SVerticalBox);
    Row(*List, Heading(BF_MENU("快速配装", "QUICK LOADOUT"), Blue), 6);
    // 每把武器分到相同高度。把真实编号交给 Pawn，由它处理选枪和部署按键。
    for (const FBfWeaponEntry& Weapon : BfContentCatalog::GetWeapons())
        List->AddSlot().FillHeight(1).Padding(0, 7, 0, 0)[Choice(uint8(Weapon.Id), true)];
    return Panel(List);
}

// 八个连续槽号中，奇偶性相同的四个人组成小队。接管会改变自己所在的槽，
// 所以每次显示都重新找队友。距离从倒地点算起，不受高空相机的位置影响。
TSharedRef<SWidget> SBfDeployOverlay::BuildSquad()
{
    const TSharedRef<SVerticalBox> List = SNew(SVerticalBox);
    Row(*List, Heading(BF_MENU("小队部署与接管", "SQUAD DEPLOYMENT"), Green), 7);
    for (int32 Index = 0; Index < 4; ++Index)
    {
        const auto SlotId = [Index](const BfFrame& F) {
            const int32 Local = F.hud.local_slot_id;
            return Local / 8 * 8 + Local % 2 + 2 * Index;
        };
        List->AddSlot().FillHeight(1)
        [
            SNew(SHorizontalBox).Visibility_Lambda([this, SlotId] {
                const auto* F = Frame();
                if (!F || F->hud.local_slot_id >= SIM_MAX_PLAYERS) return EVisibility::Collapsed;
                const int32 Id = SlotId(*F);
                // 阵亡时模型会暂时消失。用阵亡记录区分正在等待的队友和从未有人加入的空槽。
                return Id != F->hud.local_slot_id && (F->soldiers[Id].scale[0] != 0 || F->hud.stats[Id].deaths)
                    ? EVisibility::Visible : EVisibility::Collapsed;
            })
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
            [
                SNew(SBox).WidthOverride(84)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 12))
                    .Text_Lambda([this, SlotId, Index] {
                        const auto* F = Frame();
                        if (!F || F->hud.local_slot_id >= SIM_MAX_PLAYERS) return FText::GetEmpty();
                        // 队员共享阵营目录中的小队呼号，末尾数字对应队内位置。
                        const int32 Id = SlotId(*F);
                        const TCHAR* Name = BfContentCatalog::GetFaction(Id % 2).Callsign(Id / 8);
                        return FText::FromString(*Name ? FString::Printf(TEXT("%s %d"), Name, Index + 1)
                                                       : FString::Printf(TEXT("%02d"), Id));
                    })
                    .ColorAndOpacity_Lambda([this, SlotId] {
                        const auto* F = Frame();
                        return F && F->hud.local_slot_id < SIM_MAX_PLAYERS && F->health[SlotId(*F)] ? White : Muted;
                    })
                ]
            ]
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [
                Meter(Green, [this, SlotId] {
                    const auto* F = Frame();
                    return F && F->hud.local_slot_id < SIM_MAX_PLAYERS ? F->health[SlotId(*F)] * .01f : 0.f;
                })
            ]
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
            [
                SNew(SBox).WidthOverride(78).HAlign(HAlign_Right)
                [
                    SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 11)).ColorAndOpacity(Muted)
                    .Text_Lambda([this, SlotId] {
                        const auto* F = Frame();
                        if (!F || F->hud.local_slot_id >= SIM_MAX_PLAYERS) return FText::GetEmpty();
                        const int32 Id = SlotId(*F);
                        if (!F->health[Id]) return BF_MENU("等待复活", "Respawning").Current();
                        const auto& P = F->soldiers[Id].position;
                        const double Meters = FVector::Dist(FVector(P[0], P[1], P[2]), Pawn->GetKillerRecap().DeathPosition) * .01;
                        return FText::FromString(FString::Printf(TEXT("%.0f %s"), Meters, BfLanguage::Text(TEXT("米"), TEXT("m"))));
                    })
                ]
            ]
        ];
    }
    // 选 7 号点仍需等待倒计时，接管则直接换成核心给出的下一名存活队员。
    List->AddSlot().AutoHeight().Padding(0, 10, 0, 0)
    [
        SNew(SButton).ButtonStyle(&GhostButton()).IsFocusable(false).HAlign(HAlign_Center).ContentPadding(FMargin(6, 10))
        .IsEnabled_Lambda([this] { return Pawn.IsValid() && Pawn->GetSpawnStatus(7) == EBfSpawnStatus::Available; })
        .OnClicked_Lambda([this] {
            if (Pawn.IsValid()) Pawn->SelectDeploySpawnPoint(7);
            return FReply::Handled();
        })
        [
            SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 12))
            .Text_Lambda([this] {
                return Pawn.IsValid() && Pawn->GetSelectedSpawnPoint() == 7
                    ? BF_MENU("已选   ·   部署到队友身旁", "Selected   ·   Near squadmate").Current()
                    : BF_MENU("部署到队友身旁", "Deploy near squadmate").Current();
            })
            .ColorAndOpacity_Lambda([this] { return Pawn.IsValid() && Pawn->GetSelectedSpawnPoint() == 7 ? Blue : White; })
        ]
    ];
    List->AddSlot().AutoHeight().Padding(0, 8, 0, 0)
    [
        SNew(SButton).ButtonStyle(&GhostButton()).IsFocusable(false).HAlign(HAlign_Center).ContentPadding(FMargin(6, 10))
        .IsEnabled_Lambda([this] { return Pawn.IsValid() && Pawn->CanTakeOverSquad(); })
        .OnClicked_Lambda([this] {
            if (Pawn.IsValid()) Pawn->RequestSquadTakeover();
            return FReply::Handled();
        })
        [ Label(BF_MENU("[Q]  立即接管队友", "[Q]  TAKE OVER SQUADMATE"), 12, Green, TEXT("Bold")) ]
    ];
    return Panel(List);
}

// 地图底部保留一行状态栏。原来的点失效时，用琥珀色提示替代操作说明。
TSharedRef<SWidget> SBfDeployOverlay::BuildLegend()
{
    const auto Warning = [this] { return Pawn.IsValid() && Pawn->HasDeployFallback(); };
    return SNew(SBorder).BorderImage(Rail()).Padding(14, 11)
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 16, 0)[Label(BF_MENU("友军", "ALLY"), 11, Blue, TEXT("Bold"))]
        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 16, 0)[Label(BF_MENU("小队", "SQUAD"), 11, Green, TEXT("Bold"))]
        + SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 16, 0)[Label(BF_MENU("敌军", "ENEMY"), 11, Red, TEXT("Bold"))]
        + SHorizontalBox::Slot().AutoWidth()[Label(BF_MENU("×  倒地点", "×  DOWN"), 11, Red, TEXT("Bold"))]
        + SHorizontalBox::Slot().FillWidth(1).HAlign(HAlign_Right)
        [
            SNew(STextBlock).Font(BfLanguage::Font(TEXT("Medium"), 11))
            .Text_Lambda([Warning] {
                return Warning() ? BF_MENU("目标不可用，已回到大本营", "Point lost. HQ selected.").Current()
                    : BF_MENU("单击选点    /    就绪后双击部署", "Select a point   /   Double-click to deploy").Current();
            })
            .ColorAndOpacity_Lambda([Warning] { return Warning() ? Amber : Muted; })
        ]
    ];
}

// 倒计时期间只显示进度，准备好后才放出真正的主按钮。点击时再取一次最新选择。
TSharedRef<SWidget> SBfDeployOverlay::BuildConfirm()
{
    return SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] {
        return Pawn.IsValid() && Pawn->CanDeploy() ? 1 : 0;
    })
    + SWidgetSwitcher::Slot()
    [ SNew(SBorder).BorderImage(Card()).Padding(16, 0).VAlign(VAlign_Center)[Cooldown()] ]
    + SWidgetSwitcher::Slot()
    [
        SNew(SButton).ButtonStyle(&PrimaryButton()).IsFocusable(false).VAlign(VAlign_Center)
        .ContentPadding(FMargin(14, 0)).OnClicked_Lambda([this] {
            if (Pawn.IsValid()) Pawn->RequestDeploy(Pawn->GetSelectedSpawnPoint(), Pawn->GetSelectedDeployWeapon());
            return FReply::Handled();
        })
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [
                SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 13)).ColorAndOpacity(Ink)
                .Text_Lambda([this] {
                    return Pawn.IsValid() ? FText::FromString(FString::Printf(TEXT("%s  ·  %s"),
                        BfLanguage::Text(TEXT("立即部署"), TEXT("Deploy")), *SpawnName(Pawn->GetSelectedSpawnPoint())))
                        : FText::GetEmpty();
                })
            ]
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
            [ Label(BF_MENU("[空格]", "[SPACE]"), 12, Ink, TEXT("Condensed")) ]
        ]
    ];
}

TSharedRef<SWidget> SBfDeployOverlay::BuildOverview()
{
    // 保留实时港区画面。两侧固定操作区，地图独占中间剩余宽度，图例放在地图外避免遮住节点。
    return SNew(SOverlay)
    + SOverlay::Slot()[SNew(SImage).Image(Solid()).ColorAndOpacity(Ink.CopyWithNewOpacity(.22f))]
    + SOverlay::Slot().Padding(20)
    [
        SNew(SVerticalBox)
        + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 16)[BuildHeader()]
        + SVerticalBox::Slot().FillHeight(1)
        [
            SNew(SHorizontalBox)
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SBox).WidthOverride(292)
                [
                    SNew(SVerticalBox)
                    + SVerticalBox::Slot().FillHeight(1).Padding(0, 0, 0, 8)[BuildSpawns()]
                    + SVerticalBox::Slot().FillHeight(1).Padding(0, 8, 0, 0)[BuildSquad()]
                ]
            ]
            + SHorizontalBox::Slot().FillWidth(1).Padding(16, 0)
            [
                SNew(SVerticalBox)
                + SVerticalBox::Slot().FillHeight(1)
                [
                    SNew(SOverlay)
                    + SOverlay::Slot()[SNew(SBfDeployMapWidget).Pawn(Pawn)]
                    // 地图上沿留给一行简短播报。鼠标直接穿过这行字，仍能点到地图。
                    + SOverlay::Slot().HAlign(HAlign_Center).VAlign(VAlign_Top).Padding(0, 4)
                    [
                        SNew(STextBlock).Visibility(EVisibility::HitTestInvisible)
                        .Font(BfLanguage::Font(TEXT("Medium"), 11)).ColorAndOpacity(White)
                        .ShadowOffset(FVector2D(1, 1)).ShadowColorAndOpacity(Ink)
                        .Text_Lambda([this] {
                            const auto* PC = Pawn.IsValid() ? Cast<APlayerController>(Pawn->GetController()) : nullptr;
                            const auto* HUD = PC ? Cast<ABfTacticalHUD>(PC->GetHUD()) : nullptr;
                            return HUD ? FText::FromString(HUD->GetLatestKillText()) : FText::GetEmpty();
                        })
                    ]
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 10, 0, 0)[BuildLegend()]
            ]
            + SHorizontalBox::Slot().AutoWidth()
            [
                SNew(SBox).WidthOverride(302)
                [
                    SNew(SVerticalBox)
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 16)
                    [
                        Panel(SNew(SVerticalBox)
                            + SVerticalBox::Slot().AutoHeight()[Heading(BF_MENU("战斗复盘", "COMBAT REPORT"), Crimson)]
                            + SVerticalBox::Slot().AutoHeight().Padding(0, 14)[Identity()]
                            + SVerticalBox::Slot().AutoHeight()[KillerHealth()])
                    ]
                    + SVerticalBox::Slot().FillHeight(1)[BuildLoadout()]
                    + SVerticalBox::Slot().AutoHeight().Padding(0, 16, 0, 0)
                    [ SNew(SBox).HeightOverride(78)[BuildConfirm()] ]
                ]
            ]
        ]
    ];
}

#undef BF_MENU
