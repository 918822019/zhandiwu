#pragma once

#include "CoreMinimal.h"
#include "Templates/SharedPointer.h"

class FJsonObject;

// 保存平台确认过的账号配装。菜单里点选一张卡只改变暂选值，收到保存成功的响应才更新这份记录。
struct FBfLobbyLoadout
{
    int32 WeaponId = 0;
    int32 GadgetId = 0;
    int32 PerkFlags = 0;
    int64 UpdatedAt = 0;
};

// 匹配票据描述当前排队状态。只有状态为 ready 才有可用的房间地址、入场令牌和槽位；两个 64 位值保持十六进制文本以避免精度损失。
struct FBfLobbyTicket
{
    // Status 始终使用平台协议值，按钮判断和自动入场都直接读取它。
    FString DisplayStatus() const;
    // 平台已收到战报、旧房间还未退出时，票据仍会占住账号。
    bool HoldsRoom() const { return Status == TEXT("ready") || Status == TEXT("reported"); }
    FString Status;
    FString MatchId;
    FString MapId;
    FString ModeId;
    FString ServerIp;
    FString ConnectTokenHex;
    FString MapCrc64Hex;
    int32 ServerPort = 0;
    int32 SlotId = INDEX_NONE;
    int32 AssignedWeapon = 0;
    int32 TeamId = INDEX_NONE;
    int32 SquadId = INDEX_NONE;
    int32 GadgetId = 0;
    int32 PerkFlags = 0;
    int32 QueuedPlayers = 0;
};

// 玩家在对局中的五项计数。生涯汇总继承这些字段并增加场数和胜场；单局历史继承相同字段并带地图、阵营和结算时间。
struct FBfLobbyStats
{
    int32 Kills = 0;
    int32 Deaths = 0;
    int32 Headshots = 0;
    int32 Captures = 0;
    int32 BuildingsBroken = 0;
};

struct FBfLobbyCareer : FBfLobbyStats
{
    int32 Matches = 0;
    int32 Wins = 0;
};

// 平台已经算好名次。即使两人击杀数相同，也照平台给出的顺序显示。
struct FBfLobbyLeader : FBfLobbyCareer
{
    int32 Rank = 0;
    int64 UserId = 0;
    FString Username;
    double Kd = 0;
};

struct FBfLobbyHistoryItem : FBfLobbyStats
{
    FString MatchId;
    FString MapName;
    FString ModeId;
    FString MapCrc64Hex;
    int32 WinnerTeam = 0;
    int32 PlayerTeam = 0;
    int32 SlotId = 0;
    bool bWon = false;
    int64 DurationTicks = 0;
    int64 FinishedAt = 0;
};

struct FBfLobbyRoom
{
    FString MatchId;
    FString MapName;
    FString ModeId;
    FString ServerIp;
    FString MapCrc64Hex;
    int32 MaxPlayers = 0;
    int32 Port = 0;
    int32 Humans = 0;
    int32 Bots = 0;
};

// 大厅、个人战绩和排行榜独立返回，用各自的版本号通知界面只更新发生变化的列表。
struct FBfLobbyState
{
    // 在菜单读取时选择语言，切换语言不需要重新登录、查票或重发请求。
    FString DisplayStatus() const;
    FString DisplayError() const;
    bool bLoggedIn = false;
    bool bQueued = false;
    bool bQueueBusy = false;
    bool bPollInFlight = false;
    double QueueStartedAt = 0;
    FString Status;
    FString Error;
    int32 HttpErrorCode = 0;
    int64 UserId = 0;
    FString SessionToken;
    FBfLobbyLoadout Loadout;
    FBfLobbyTicket Ticket;
    FBfLobbyCareer Career;
    TArray<FBfLobbyHistoryItem> History;
    uint64 HistoryRevision = 0;
    TArray<FBfLobbyLeader> Leaderboard;
    uint64 LeaderboardRevision = 0;
    int32 QueuedPlayers = 0;
    TArray<FBfLobbyRoom> Rooms;
    uint64 RoomRevision = 0;
};

// 本地菜单通过该对象访问 Go 平台的 HTTP 接口。HTTP 负责登录、排队、查票和战绩，得到票据后真正的对局 UDP 连接另由场景中的导演建立。
class BFCLIENT_API FBfLobbyClient : public TSharedFromThis<FBfLobbyClient>
{
public:
    // 界面读取客户端维护的同一份状态，避免每次复制房间列表。引用依赖这个大厅客户端的生命周期。
    const FBfLobbyState& GetState() const { return State; }
    void SetServerUrl(const FString& Url);
    void Login(const FString& Url, const FString& Username, const FString& Password);
    void Logout();
    void SaveLoadout(int32 WeaponId, int32 GadgetId, int32 PerkFlags);
    // 留空时由平台决定地图，传入目录中的编号时只匹配这张地图。
    void EnqueueMatchmaking(int32 MinHumans, int32 FillBots, const FString& MapId = FString(),
                            const FString& ModeId = FString());
    void PollTicket();
    void CancelMatchmaking();
    void LeaveMatch();
    void RefreshLists();
    void FetchHistory();
    void FetchRooms();
    void FetchLeaderboard();

private:
    enum class ECall : uint8 { Login, Logout, Loadout, Enqueue, Poll, Cancel, Leave, History, Rooms, Leaderboard };
    void Send(ECall Call, const TCHAR* Verb, const TCHAR* Path, TSharedPtr<FJsonObject> Body = nullptr);
    bool ApplyResponse(ECall Call, const FJsonObject& Object);
    void SetError(FString Reason = FString(), int32 HttpCode = 0);
    void UpdateBusyFlags();
    void ResetSession();

    FString ServerUrl = TEXT("http://127.0.0.1:18080");
    FBfLobbyState State;
    // 请求编号用于忽略退出账号或队列之前发出的旧请求。
    uint64 NextId = 0;
    TMap<ECall, uint64> Active;
};
