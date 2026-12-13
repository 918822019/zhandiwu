#include "SBfGameMenuOverlay.h"

// 大厅：账号、配装、排队与房间列表共用一个网络客户端。
#include "BfMenuWidgets.h"
#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfLobbyClient.h"
#include "BfRenderDirectorActor.h"
#include "BfUserSettings.h"
#include "HAL/PlatformTime.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSpinBox.h"
#include "Widgets/Layout/SUniformGridPanel.h"
#include "Widgets/Notifications/SProgressBar.h"

using namespace BfMenuWidgets;
using namespace BfSlateStyle;

namespace
{
// 标签保留单位，横条只表示数值占本组最大值的比例。列宽要能容下较长的英文单位。
// 对比条只负责显示，把比例限制到 0 到 1 不会改变游戏里的装备数据。
TSharedRef<SWidget> ComparisonBar(const FBfMenuText& Name, float Fraction, FLinearColor Fill = Blue)
{
    return SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [ SNew(SBox).WidthOverride(122)[Label(Name, 10, Muted)] ]
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [ SNew(SBox).HeightOverride(5)[SNew(SProgressBar).Style(&FrostBarStyle())
            .BorderPadding(FVector2D::ZeroVector).Percent(FMath::Clamp(Fraction, 0.f, 1.f)).FillColorAndOpacity(Fill)] ];
}
}

// 已经拿到入场票时，必须先离开该房间，才可以更改匹配条件。
bool SBfGameMenuOverlay::CanChooseMatch() const
{
    const auto& State = Lobby->GetState();
    return !State.bQueued && !State.bQueueBusy && !State.Ticket.HoldsRoom();
}

void SBfGameMenuOverlay::ClearAccountSelection()
{
    // 不让上一个账号的暂选配装或失败票据影响下一次登录。
    SelectedWeapon = SelectedGadget = SelectedPerks = INDEX_NONE;
    HandledTicket.Reset();
    bJoinFailed = false;
    NextPollTime = 0;
    Feedback.Reset();
}

TSharedRef<SWidget> SBfGameMenuOverlay::ModePicker()
{
    // 按钮只改变下一局请求里的模式编号，当前正在运行的对局不会被改变。
    const auto Grid = SNew(SUniformGridPanel).SlotPadding(FMargin(3));
    int32 Index = 0;
    for (const FBfModeEntry& Mode : BfContentCatalog::GetModes())
    {
        const FString Id = Mode.Id;
        Grid->AddSlot(Index % 2, Index / 2)
        [
            SNew(SBorder).Padding(2).BorderImage_Lambda([this, Id] {
                return Id == QueueModeId ? Equipped() : BfSlateStyle::Card();
            })
            [
                SNew(SButton).ButtonStyle(&CardButton()).HAlign(HAlign_Center).ContentPadding(FMargin(6, 8))
                .IsEnabled_Lambda([this] { return CanChooseMatch(); })
                .OnClicked_Lambda([this, Id] { QueueModeId = Id; return FReply::Handled(); })
                [Label(FBfMenuText(Mode.NameZh, Mode.NameEn), 11, White, TEXT("Bold"))]
            ]
        ];
        ++Index;
    }
    return Grid;
}

TSharedRef<SWidget> SBfGameMenuOverlay::LoadoutPicker(bool bPerks)
{
    const auto Grid = SNew(SUniformGridPanel).SlotPadding(FMargin(4));
    const auto& Items = bPerks ? BfContentCatalog::GetPerks() : BfContentCatalog::GetGadgets();
    for (int32 Index = 0; Index < Items.Num(); ++Index)
    {
        const auto& Item = Items[Index];
        const int32 Value = Item.Value;
        const auto IsChosen = [this, bPerks, Value] {
            const auto& Saved = Lobby->GetState().Loadout;
            if (!bPerks) return (SelectedGadget == INDEX_NONE ? Saved.GadgetId : SelectedGadget) == Value;
            const int32 Flags = SelectedPerks == INDEX_NONE ? Saved.PerkFlags : SelectedPerks;
            return (Flags & Value) != 0;
        };
        // 道具点击后只保留一个编号。每个技能则只修改自己的那一位，取消勾选时不会清空其他技能。
        Grid->AddSlot(Index % 2, Index / 2)
        [
            SNew(SBorder).BorderImage_Lambda([IsChosen] { return IsChosen() ? Equipped() : BfSlateStyle::Card(); })
            .Padding(10, 8)
            [
                SNew(SCheckBox).Style(&FrostCheckBoxStyle())
                .IsChecked_Lambda([IsChosen] { return IsChosen() ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
                .OnCheckStateChanged_Lambda([this, bPerks, Value](ECheckBoxState Checked) {
                    if (!bPerks)
                    {
                        SelectedGadget = Value;
                        return;
                    }
                    if (SelectedPerks == INDEX_NONE) SelectedPerks = Lobby->GetState().Loadout.PerkFlags;
                    if (Checked == ECheckBoxState::Checked) SelectedPerks |= Value;
                    else SelectedPerks &= ~Value;
                })
                .ToolTipText_Lambda([Summary = FBfMenuText(Item.SummaryZh, Item.SummaryEn)] { return Summary.Current(); })
                [Label(FBfMenuText(Item.NameZh, Item.NameEn), 11, White, TEXT("Bold"))]
            ]
        ];
    }
    return Grid;
}

// 大厅页面的操作顺序是登录、选择配装并保存、请求匹配、等待票据。密码只从输入框取给登录请求，随即清空显示。
TSharedRef<SWidget> SBfGameMenuOverlay::BuildLobby()
{
    const TSharedRef<SVerticalBox> Box = SNew(SVerticalBox);
    Row(*Box, PageTitle(BF_MENU("大厅与配装", "Lobby & armory")), 12);
    const TSharedRef<SVerticalBox> Account = SNew(SVerticalBox);
    Row(*Account, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [CardTitle(BF_MENU("平台账号", "Platform account"))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            SNew(SBox).Padding(0, 0, 10, 0).Visibility_Lambda([this] {
                return Lobby->GetState().bLoggedIn ? EVisibility::Visible : EVisibility::Collapsed;
            })
            [Action(BF_MENU("退出登录", "Sign Out"), [this] {
                Lobby->Logout();
                ClearAccountSelection();
                Password->SetText(FText::GetEmpty());
            })]
        ]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            Pill(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10))
                .ColorAndOpacity_Lambda([this] { return FSlateColor(Lobby->GetState().bLoggedIn ? Green : Muted); })
                .Text_Lambda([this] {
                    const FBfLobbyState& State = Lobby->GetState();
                    return State.bLoggedIn
                        ? FText::FromString(FString::Printf(TEXT("%s · %lld"), BfLanguage::Text(TEXT("已登录"), TEXT("Signed in")),
                                                           static_cast<long long>(State.UserId)))
                        : BF_MENU("未登录", "Signed out").Current();
                }))
        ], 12);
    Row(*Account, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1.6f).Padding(0, 0, 12, 0)
        [SettingField(BF_MENU("平台地址", "Platform URL"), &FBfUserSettings::ServerUrl)]
        + SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 12, 0)
        [SettingField(BF_MENU("账号", "Username"), &FBfUserSettings::LastUsername)]
        + SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 12, 0)
        [NamedControl(BF_MENU("密码", "Password"), SAssignNew(Password, SEditableTextBox)
            .Style(&DarkInputStyle()).Font(BfLanguage::Font(TEXT("Regular"), 11)).IsPassword(true))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Bottom)
        [
            Action(BF_MENU("登录 / 注册", "Login / Register"), [this] {
                if (!Pawn.IsValid()) return;
                const auto& Settings = Pawn->GetUserSettings();
                ClearAccountSelection();
                // 只保存平台地址、直连地址和账号名。密码只传给本次登录请求。
                if (!FBfUserSettings::SaveConnection(Settings))
                    SetFeedback(BF_MENU("未能保存连接信息", "Could not save connection details"), true);
                Lobby->Login(Settings.ServerUrl, Settings.LastUsername, Password->GetText().ToString());
                Password->SetText(FText::GetEmpty());
            }, AmberButton())
        ], 0);
    Row(*Box, GlassCard(Account), 12);

    // 三组卡片都只是本地暂选，点一次保存才把整份配装交给平台。
    const auto Armory = SNew(SVerticalBox);
    Row(*Armory, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 12, 0)
        [Pill(CardTitle(BF_MENU("军械库 · 主武器配置", "Armory · Primary loadout")))]
        + SHorizontalBox::Slot().AutoWidth()
        [
            Action(BF_MENU("保存配装", "Save loadout"), [this] {
                Feedback.Reset();
                const auto& Loadout = Lobby->GetState().Loadout;
                const int32 Weapon = SelectedWeapon == INDEX_NONE ? Loadout.WeaponId : SelectedWeapon;
                const int32 Gadget = SelectedGadget == INDEX_NONE ? Loadout.GadgetId : SelectedGadget;
                const int32 Perks = SelectedPerks == INDEX_NONE ? Loadout.PerkFlags : SelectedPerks;
                Lobby->SaveLoadout(Weapon, Gadget, Perks);
            }, AmberButton())
        ], 10);
    // 先找出本次目录的最大值。新武器加入后，所有对比条仍共用同一把尺子。
    const auto& Weapons = BfContentCatalog::GetWeapons();
    float MaxSpeed = 1.f, MaxAmmo = 1.f;
    for (const FBfWeaponEntry& Weapon : Weapons)
    {
        MaxSpeed = FMath::Max(MaxSpeed, Weapon.MuzzleSpeedMps);
        MaxAmmo = FMath::Max(MaxAmmo, float(Weapon.Ammo));
    }
    const TSharedRef<SUniformGridPanel> Cards = SNew(SUniformGridPanel);
    for (const FBfWeaponEntry& Weapon : Weapons)
    {
        // 界面从 1 开始编号，保存时仍把原始 id 传给平台。
        const int32 Index = Weapon.Id;
        const FString Prefix = FString::Printf(TEXT("%d  "), Index + 1);
        // 黄色描边代表当前选项。“已装备”只有在平台确认保存后才显示，避免把预览当成已保存。
        const auto IsSelected = [this, Index] {
            const int32 Chosen = SelectedWeapon == INDEX_NONE ? Lobby->GetState().Loadout.WeaponId : SelectedWeapon;
            return Chosen == Index;
        };
        const TSharedRef<SVerticalBox> Body = SNew(SVerticalBox);
        Row(*Body, SNew(SHorizontalBox)
            + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
            [Label(FBfMenuText(Prefix + Weapon.NameZh, Prefix + Weapon.NameEn), 13, White, TEXT("Bold"))]
            + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
            [
                SNew(SBox).Visibility_Lambda([IsSelected] { return IsSelected() ? EVisibility::Visible : EVisibility::Collapsed; })
                [Pill(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 10)).ColorAndOpacity(Amber)
                    .Text_Lambda([this, Index] {
                        const auto& State = Lobby->GetState();
                        return State.bLoggedIn && State.Loadout.WeaponId == Index
                            ? BF_MENU("已装备", "Equipped").Current() : BF_MENU("已选中", "Selected").Current();
                    }))]
            ], 6);
        Row(*Body, Label(FBfMenuText(Weapon.SummaryZh, Weapon.SummaryEn), 11, Muted), 12);
        Row(*Body, ComparisonBar(FBfMenuText(FString::Printf(TEXT("初速 %.0f 米/秒"), Weapon.MuzzleSpeedMps),
            FString::Printf(TEXT("Velocity %.0f m/s"), Weapon.MuzzleSpeedMps)), Weapon.MuzzleSpeedMps / MaxSpeed), 6);
        Row(*Body, ComparisonBar(FBfMenuText(FString::Printf(TEXT("弹匣 %d 发"), Weapon.Ammo),
            FString::Printf(TEXT("Mag. %d rounds"), Weapon.Ammo)), Weapon.Ammo / MaxAmmo, Amber), 0);
        Cards->AddSlot(Index % 2, Index / 2).HAlign(HAlign_Fill).VAlign(VAlign_Fill)
        [
            SNew(SBox).Padding(FMargin(Index % 2 ? 8 : 0, Index / 2 ? 8 : 0, Index % 2 ? 0 : 8, Index / 2 ? 0 : 8))
            [
                SNew(SBorder).BorderImage_Lambda([IsSelected] { return IsSelected() ? Equipped() : BfSlateStyle::Card(); })
                .Padding(2)
                [
                    SNew(SButton).ButtonStyle(&CardButton()).HAlign(HAlign_Fill).VAlign(VAlign_Center)
                    .ContentPadding(FMargin(14, 10))
                    .OnClicked_Lambda([this, Index] { SelectedWeapon = Index; return FReply::Handled(); })
                    [Body]
                ]
            ]
        ];
    }
    Row(*Armory, Cards, 12);
    Row(*Armory, TwoColumns(
        GlassCard(NamedControl(BF_MENU("战术道具 · 单选  [G]", "Tactical gadget · Choose one  [G]"), LoadoutPicker(false))),
        GlassCard(NamedControl(BF_MENU("被动技能 · 多选", "Passive perks · Choose any"), LoadoutPicker(true)))), 12);

    // 真人和电脑玩家总数最多 64。提高真人下限时同时缩小补位上限，排队期间锁定条件。
    const TSharedRef<SVerticalBox> Queue = SNew(SVerticalBox);
    const auto QueueStatus = [this] {
        const auto& State = Lobby->GetState();
        if (!State.bQueued)
        {
            const FString Status = State.Ticket.DisplayStatus();
            return Status.IsEmpty() ? BF_MENU("未排队", "Idle").Current() : FText::FromString(Status);
        }
        const int32 Elapsed = FMath::Max(0, static_cast<int32>(FPlatformTime::Seconds() - State.QueueStartedAt));
        return FText::FromString(FString::Printf(TEXT("%s %02d:%02d · %d %s"),
            BfLanguage::Text(TEXT("排队中"), TEXT("Queued")), Elapsed / 60, Elapsed % 60, State.Ticket.QueuedPlayers,
            BfLanguage::Text(TEXT("人"), TEXT("waiting"))));
    };
    Row(*Queue, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [CardTitle(BF_MENU("快速匹配", "Quick match"))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [Pill(SNew(STextBlock).Font(BfLanguage::Font(TEXT("Bold"), 11)).ColorAndOpacity(Blue).Text_Lambda(QueueStatus))]);
    Row(*Queue, NamedControl(BF_MENU("匹配地图", "Match map"), MapPicker(false)));
    Row(*Queue, NamedControl(BF_MENU("对局模式", "Game mode"), ModePicker()));
    Row(*Queue, TwoColumns(
        NamedControl(BF_MENU("最少真人数", "Min. players"), SNew(SSpinBox<int32>)
            .IsEnabled_Lambda([this] { return CanChooseMatch(); })
            .Style(&DarkSpinBoxStyle()).Font(BfLanguage::Font(TEXT("Regular"), 12))
            .MinValue(1).MaxValue(64).Value_Lambda([this] { return MinHumans; })
            .OnValueChanged_Lambda([this](int32 Value) {
                MinHumans = Value;
                FillBots = FMath::Min(FillBots, 64 - Value);
            })),
        NamedControl(BF_MENU("电脑玩家补位", "AI fill"), SNew(SSpinBox<int32>)
            .IsEnabled_Lambda([this] { return CanChooseMatch(); })
            .Style(&DarkSpinBoxStyle()).Font(BfLanguage::Font(TEXT("Regular"), 12))
            .MinValue(0).MaxValue_Lambda([this] { return TOptional<int32>(64 - MinHumans); })
            .Value_Lambda([this] { return FillBots; })
            .OnValueChanged_Lambda([this](int32 Value) { FillBots = Value; }))));
    const auto Find = Action(BF_MENU("开始匹配", "Find match"), [this] {
        Feedback.Reset();
        Lobby->EnqueueMatchmaking(MinHumans, FillBots, QueueMapId, QueueModeId);
    }, PrimaryButton());
    Find->SetEnabled(TAttribute<bool>::CreateLambda([this] { return CanChooseMatch() && Lobby->GetState().bLoggedIn; }));
    const auto Cancel = Action(BF_MENU("取消排队", "Cancel queue"), [this] {
        Feedback.Reset();
        Lobby->CancelMatchmaking();
    }, DangerButton());
    Cancel->SetEnabled(TAttribute<bool>::CreateLambda([this] {
        return Lobby->GetState().bQueued && !Lobby->GetState().bQueueBusy;
    }));
    Row(*Queue, TwoColumns(Find, Cancel), 0);
    const auto Leave = Action(BF_MENU("离开匹配", "Leave Match"), [this] {
        Feedback.Reset();
        Lobby->LeaveMatch();
    }, DangerButton());
    Leave->SetVisibility(TAttribute<EVisibility>::CreateLambda([this] {
        const auto& Ticket = Lobby->GetState().Ticket;
        return Ticket.HoldsRoom() || Ticket.Status == TEXT("finished") || Ticket.Status == TEXT("failed")
            ? EVisibility::Visible : EVisibility::Collapsed;
    }));
    Leave->SetEnabled(TAttribute<bool>::CreateLambda([this] { return !Lobby->GetState().bQueueBusy; }));
    Queue->AddSlot().AutoHeight().Padding(0, 8, 0, 0)[Leave];
    const TSharedRef<SButton> Retry = Action(BF_MENU("重新连接", "Retry connection"), [this] { JoinTicket(); });
    Retry->SetEnabled(TAttribute<bool>::CreateLambda([this] { return !Lobby->GetState().bQueueBusy; }));
    Retry->SetVisibility(TAttribute<EVisibility>::CreateLambda([this] {
        const auto& Ticket = Lobby->GetState().Ticket;
        return Ticket.Status == TEXT("ready") && Ticket.ConnectTokenHex == HandledTicket && bJoinFailed
            ? EVisibility::Visible : EVisibility::Collapsed;
    }));
    Queue->AddSlot().AutoHeight().Padding(0, 8, 0, 0)[Retry];

    const TSharedRef<SVerticalBox> Rooms = SNew(SVerticalBox);
    Row(*Rooms, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
        [CardTitle(BF_MENU("活跃房间", "Active rooms"))]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [
            Action(BF_MENU("刷新房间", "Refresh rooms"), [this] {
                if (!Pawn.IsValid()) return;
                Feedback.Reset();
                Lobby->SetServerUrl(Pawn->GetUserSettings().ServerUrl);
                Lobby->FetchRooms();
            })
        ]);
    // 限制房间列表的高度。列表滚到底后，滚轮继续向下浏览整页的军械库。
    RoomList = SNew(SVerticalBox);
    Row(*Rooms, SNew(SBox).MaxDesiredHeight(330)
        [Scroll(RoomList.ToSharedRef(), true)], 0);
    // 把最常用的匹配入口放在账号下方，避免玩家每次排队都要先滚过所有配装。
    Row(*Box, SNew(SHorizontalBox)
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Top).Padding(0, 0, 8, 0)[GlassCard(Queue)]
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Top).Padding(8, 0, 0, 0)[GlassCard(Rooms)], 12);
    Row(*Box, Armory, 0);
    return Box;
}

// 把平台确认的装备和连接信息交给导演，避免把菜单里尚未保存的道具带入对局。
// 保留已处理的令牌防止重复入场，失败后回到大厅供手动重试。
void SBfGameMenuOverlay::JoinTicket()
{
    if (!Director()) return;
    const FBfLobbyTicket& Ticket = Lobby->GetState().Ticket;
    HandledTicket = Ticket.ConnectTokenHex;
    bJoinFailed = !Director()->ConnectWithLobbyTicket(Ticket.ServerIp, Ticket.ServerPort, Ticket.ConnectTokenHex,
                                                     Ticket.MapCrc64Hex, Ticket.SlotId, Ticket.AssignedWeapon, Ticket.ModeId,
                                                     Ticket.GadgetId);
    if (bJoinFailed)
    {
        SelectPage(EPage::Lobby);
        SetFeedback(BF_MENU("无法加入匹配到的房间", "Could not join the assigned room"), true);
        Pawn->SetMenuOpen(true);
        return;
    }
    SetFeedback(BF_MENU("正在加入匹配到的房间", "Joining assigned room"));
    Pawn->SetMenuOpen(false);
}

// Pawn 会不断调用本函数，但仅当排队中、没有请求正在执行且到达下次查票时刻时才发送 HTTP 请求。新 ready 令牌只自动尝试一次入场。
void SBfGameMenuOverlay::UpdateLobby()
{
    const FBfLobbyState& State = Lobby->GetState();
    const double Now = FPlatformTime::Seconds();
    if (State.bQueued && !State.bPollInFlight && !State.bQueueBusy && Now >= NextPollTime)
    {
        NextPollTime = Now + 1.0;
        Lobby->PollTicket();
    }
    // 登录时可能找回另一次会话的排队票。卡片要标出平台锁定的地图和模式。
    if (State.bQueued || State.Ticket.HoldsRoom())
    {
        if (!State.Ticket.MapId.IsEmpty() && QueueMapId != State.Ticket.MapId) QueueMapId = State.Ticket.MapId;
        if (!State.Ticket.ModeId.IsEmpty() && QueueModeId != State.Ticket.ModeId) QueueModeId = State.Ticket.ModeId;
    }
    if (!State.bQueueBusy && State.Ticket.Status == TEXT("ready") && HandledTicket != State.Ticket.ConnectTokenHex)
        JoinTicket();
    if (State.Ticket.Status != TEXT("ready") && !HandledTicket.IsEmpty())
    {
        HandledTicket.Reset();
        bJoinFailed = false;
    }
    if (Pawn.IsValid() && Pawn->IsMenuOpen())
    {
        if (Page == EPage::Lobby)
            RefreshRoomList();
        else if (Page == EPage::Career)
        {
            RefreshHistoryList();
            RefreshLeaderboard();
        }
    }
}

// RoomRevision 是房间列表的版本号。只有服务器给了新列表，才清掉旧行并新建控件。
void SBfGameMenuOverlay::RefreshRoomList()
{
    const auto& State = Lobby->GetState();
    if (LastRoomRevision == State.RoomRevision)
        return;
    LastRoomRevision = State.RoomRevision;
    RoomList->ClearChildren();
    if (State.Rooms.IsEmpty())
        Row(*RoomList, Paragraph(BF_MENU("暂无房间，点击“刷新房间”重新查询。", "No rooms yet. Select Refresh rooms to check again."), 11, Muted));
    for (const auto& Room : State.Rooms)
    {
        const auto Map = MapAndMode(Room.MapName, Room.MapCrc64Hex, Room.ModeId);
        const FString Address = FString::Printf(TEXT("%s:%d"), *Room.ServerIp, Room.Port);
        const FString Capacity = Room.MaxPlayers > 0
            ? FString::Printf(TEXT("  ·  %d/%d"), Room.Humans + Room.Bots, Room.MaxPlayers) : FString();
        const FBfMenuText Details(
            FString::Printf(TEXT("端口 %d  ·  %d 名真人  ·  %d 名电脑玩家"), Room.Port, Room.Humans, Room.Bots) + Capacity,
            FString::Printf(TEXT("Port %d  ·  %d players  ·  %d AI"), Room.Port, Room.Humans, Room.Bots) + Capacity);
        Row(*RoomList, SNew(SBorder).BorderImage(BfSlateStyle::Card()).Padding(FMargin(12, 8))
            [
                SNew(SVerticalBox)
                + SVerticalBox::Slot().AutoHeight()
                [Paragraph(Map, 12, White)]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 3, 0, 3)
                [Label(Details, 10, Muted)]
                + SVerticalBox::Slot().AutoHeight()
                [Paragraph(FBfMenuText(Room.MatchId, Room.MatchId), 9, Muted)]
                + SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Left).Padding(0, 6, 0, 0)
                [Action(BF_MENU("填入直连地址", "Fill direct address"), [this, Address] {
                    // 房间摘要没有玩家令牌，填入地址后让玩家确认是否直连。
                    if (!Pawn.IsValid()) return;
                    Pawn->GetUserSettings().DirectEndpoint = Address;
                    SelectPage(EPage::Play);
                    SetFeedback(BF_MENU("已填入地址，受限房间仍需匹配票据。", "Address filled. Private rooms still require a ticket."));
                })]
            ], 6);
    }
}
