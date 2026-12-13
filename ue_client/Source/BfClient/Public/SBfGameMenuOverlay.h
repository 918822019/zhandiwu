#pragma once

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"

class ABfFirstPersonPawn;
class ABfRenderDirectorActor;
class FBfLobbyClient;
class SButton;
class SEditableTextBox;
class SVerticalBox;
struct FBfUserSettings;

// 同一控件保留两份文本。更换语言时，Slate 只更新显示值，输入焦点、滚动位置和大厅会话均保持不变。
struct FBfMenuText
{
    FBfMenuText(const FString& InChinese, const FString& InEnglish)
        : Chinese(FText::FromString(InChinese)), English(FText::FromString(InEnglish)) {}
    FText Current() const;

    FText Chinese;
    FText English;
};

// 这是 UE Slate 菜单控件，由本地 Pawn 放到游戏视口。它负责处理按钮和页面状态；HTTP 请求交给 Lobby，对局核心的切换交给场景导演。
class BFCLIENT_API SBfGameMenuOverlay : public SCompoundWidget
{
public:
    // Slate 用这组宏声明创建控件时能传哪些参数，例如角色引用；实际接收和组装子控件发生在 Construct。
    SLATE_BEGIN_ARGS(SBfGameMenuOverlay) {}
        SLATE_ARGUMENT(ABfFirstPersonPawn*, OwnerPawn)
    SLATE_END_ARGS()

    void Construct(const FArguments& Args);
    // 允许 Slate 把键盘焦点交给菜单控件，打开界面后它才有机会接收按键事件。
    virtual bool SupportsKeyboardFocus() const override { return true; }
    void UpdateLobby();

private:
    enum class EPage { Play, Lobby, Career, Settings };
    TSharedRef<SWidget> BuildPlay();
    // 两页共用地图按钮。本地按钮立刻开局，排队按钮只记录偏好。
    TSharedRef<SWidget> MapPicker(bool bLocal);
    TSharedRef<SWidget> ModePicker();
    TSharedRef<SWidget> LoadoutPicker(bool bPerks);
    bool CanChooseMatch() const;
    void ClearAccountSelection();
    TSharedRef<SWidget> BuildLobby();
    TSharedRef<SWidget> BuildCareer();
    TSharedRef<SWidget> BuildSettings();
    TSharedRef<SWidget> LanguagePicker();
    void SelectPage(EPage Target);
    void SetFeedback(const FBfMenuText& Message, bool bWarning = false);
    TSharedRef<SWidget> SettingSlider(const FBfMenuText& Label, float FBfUserSettings::* Member, float Min, float Max);
    TSharedRef<SWidget> SettingToggle(const FBfMenuText& Label, bool FBfUserSettings::* Member);
    TSharedRef<SWidget> SettingField(const FBfMenuText& Label, FString FBfUserSettings::* Member);

    ABfRenderDirectorActor* Director() const;
    void RestartLocal();
    void DirectConnect();
    void JoinTicket();
    FText Footer() const;
    EVisibility MenuVisibility() const;
    EVisibility MatchBarVisibility() const;
    void RefreshRoomList();
    void RefreshHistoryList();
    void RefreshLeaderboard();

    // 菜单只弱引用场景里的 Pawn，访问前先检查它是否仍有效；大厅客户端则由菜单用共享指针持有。关卡退出时两者可以按各自的生命周期释放。
    TWeakObjectPtr<ABfFirstPersonPawn> Pawn;
    TSharedPtr<FBfLobbyClient> Lobby;
    TSharedPtr<SEditableTextBox> Password;
    TSharedPtr<SVerticalBox> RoomList;
    TSharedPtr<SVerticalBox> HistoryList;
    TSharedPtr<SVerticalBox> LeaderboardList;
    EPage Page = EPage::Play;
    TArray<TSharedPtr<SButton>> NavButtons;
    int32 SelectedWeapon = INDEX_NONE;
    // 未做选择时沿用平台配装。零是有效的道具编号，也表示没有勾选技能。
    int32 SelectedGadget = INDEX_NONE;
    int32 SelectedPerks = INDEX_NONE;
    FString QueueMapId;
    FString QueueModeId;
    int32 MinHumans = 1;
    int32 FillBots = 7;
    TOptional<FBfMenuText> Feedback;
    bool bFeedbackWarning = false;
    // 保存已尝试连接的入场令牌，防止界面每帧都为同一张票开新连接；失败后由重试按钮显式再试。
    FString HandledTicket;
    bool bJoinFailed = false;
    double NextPollTime = 0;
    uint64 LastRoomRevision = MAX_uint64;
    uint64 LastHistoryRevision = MAX_uint64;
    uint64 LastLeaderboardRevision = MAX_uint64;
};
