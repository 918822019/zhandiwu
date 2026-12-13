#include "BfLobbyClient.h"

#include "BfContentCatalog.h"
#include "BfLanguage.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "GenericPlatform/GenericPlatformHttp.h"
#include "HAL/PlatformTime.h"
#include "HttpModule.h"
#include "Interfaces/IHttpRequest.h"
#include "Interfaces/IHttpResponse.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#endif

namespace
{
FString LobbyStatus(const FString& Status)
{
    using BfLanguage::Text;
    if (Status == TEXT("idle")) return Text(TEXT("未在排队"), TEXT("Queue idle"));
    if (Status == TEXT("queued")) return Text(TEXT("正在匹配"), TEXT("Matchmaking"));
    if (Status == TEXT("cancelled")) return Text(TEXT("已取消排队"), TEXT("Queue cancelled"));
    if (Status == TEXT("starting")) return Text(TEXT("正在启动房间"), TEXT("Starting room"));
    if (Status == TEXT("ready")) return Text(TEXT("房间已就绪"), TEXT("Room ready"));
    if (Status == TEXT("failed")) return Text(TEXT("对局失败"), TEXT("Match failed"));
    if (Status == TEXT("finished")) return Text(TEXT("对局已结束"), TEXT("Match finished"));
    if (Status == TEXT("reported")) return Text(TEXT("战绩已上报"), TEXT("Results submitted"));
    if (Status == TEXT("Signing in")) return Text(TEXT("正在登录"), TEXT("Signing in"));
    if (Status == TEXT("Signed in")) return Text(TEXT("已登录"), TEXT("Signed in"));
    if (Status == TEXT("Signed out")) return Text(TEXT("已退出登录"), TEXT("Signed out"));
    if (Status == TEXT("Loadout saved")) return Text(TEXT("配装已保存"), TEXT("Loadout saved"));
    return Status.IsEmpty() || !BfLanguage::IsChinese() ? Status : FString(TEXT("平台状态已更新"));
}

// 已知错误逐条翻译。新版本返回的陌生错误保留状态码，避免把后台英文和调试细节直接塞进中文界面。
FString LobbyError(const FString& Reason)
{
    if (!BfLanguage::IsChinese() || Reason.IsEmpty()) return Reason;
    static constexpr struct { const TCHAR* Key; const TCHAR* Chinese; } Messages[] = {
        {TEXT("Enter an HTTP or HTTPS platform address."), TEXT("请输入以 http:// 或 https:// 开头的平台地址。")},
        {TEXT("Log in to the platform first."), TEXT("请先登录平台。")},
        {TEXT("Could not encode the platform request."), TEXT("无法生成平台请求。")},
        {TEXT("Platform request failed. Check the server address and connection."), TEXT("无法连接平台，请检查服务器地址和网络连接。")},
        {TEXT("Unexpected platform response."), TEXT("平台返回的数据格式异常。")},
        {TEXT("Could not start the platform request."), TEXT("无法向平台发送请求。")},
        {TEXT("Wait for the loadout to finish saving before entering matchmaking."), TEXT("正在保存配装，请稍后再开始匹配。")},
        {TEXT("Platform request failed."), TEXT("平台请求失败。")},
        {TEXT("platform operation failed"), TEXT("平台操作失败，请稍后重试。")},
        {TEXT("invalid JSON body"), TEXT("请求中的 JSON 格式无效。")},
        {TEXT("unexpected JSON data"), TEXT("请求包含多余的 JSON 数据。")},
        {TEXT("invalid or expired session"), TEXT("登录已失效，请重新登录。")},
        {TEXT("invalid username or password"), TEXT("用户名或密码格式无效。")},
        {TEXT("invalid credentials"), TEXT("用户名或密码错误。")},
        {TEXT("too many requests"), TEXT("操作太频繁，请稍后重试。")},
        {TEXT("invalid user_id"), TEXT("玩家编号无效。")},
        {TEXT("player not found"), TEXT("找不到该玩家。")},
        {TEXT("party not found"), TEXT("找不到该小队。")},
        {TEXT("room not found"), TEXT("房间已关闭或不存在。")},
        {TEXT("invalid sort"), TEXT("排行榜的排序方式无效。")},
        {TEXT("limit must be an integer"), TEXT("查询条数必须是整数。")},
        {TEXT("invalid loadout"), TEXT("配装无效。")},
        {TEXT("invalid match data"), TEXT("对局数据无效。")},
        {TEXT("invalid room credentials"), TEXT("房间凭证无效。")},
        {TEXT("room state conflict"), TEXT("房间状态已变化，请刷新后重试。")},
        {TEXT("room startup failed"), TEXT("房间启动失败。")},
        {TEXT("room exited unsuccessfully"), TEXT("房间异常关闭。")},
        {TEXT("room exited without report"), TEXT("房间关闭前未提交战绩。")}
    };
    for (const auto& Entry : Messages)
        if (Reason.Equals(Entry.Key, ESearchCase::CaseSensitive)) return Entry.Chinese;
    return TEXT("平台操作失败，请刷新后重试。");
}

// 登录配装和匹配票据都按本机目录检查编号。服务端发来未知编号时，保留上次有效的数据。
bool ReadLoadout(const FJsonObject& Object, FBfLobbyLoadout& Out)
{
    return Object.TryGetNumberField(TEXT("primary_weapon_id"), Out.WeaponId)
        && BfContentCatalog::FindWeapon(Out.WeaponId)
        && Object.TryGetNumberField(TEXT("gadget_id"), Out.GadgetId)
        && Object.TryGetNumberField(TEXT("perk_flags"), Out.PerkFlags)
        && Object.TryGetNumberField(TEXT("updated_at"), Out.UpdatedAt);
}

// 先读取票据状态，仍在排队时无需房间地址。只有 ready 才要求同时具备合法端口、玩家槽号、武器、令牌和地图校验值。
bool ReadTicket(const FJsonObject& Object, FBfLobbyTicket& Out)
{
    if (!Object.TryGetStringField(TEXT("status"), Out.Status))
        return false;
    Object.TryGetNumberField(TEXT("queued_players"), Out.QueuedPlayers);
    // 老票据没有这些字段时沿用默认值，进入房间的必填项仍逐一检查。
    Object.TryGetStringField(TEXT("map_id"), Out.MapId);
    Object.TryGetStringField(TEXT("mode_id"), Out.ModeId);
    Object.TryGetNumberField(TEXT("team_id"), Out.TeamId);
    Object.TryGetNumberField(TEXT("squad_id"), Out.SquadId);
    Object.TryGetNumberField(TEXT("gadget_id"), Out.GadgetId);
    Object.TryGetNumberField(TEXT("perk_flags"), Out.PerkFlags);
    if (Out.Status != TEXT("ready"))
        return true;
    // 令牌和地图校验值用十六进制字符串传输，避免转成浮点数丢失精度。
    return Object.TryGetStringField(TEXT("match_id"), Out.MatchId)
        && Object.TryGetStringField(TEXT("server_ip"), Out.ServerIp) && !Out.ServerIp.IsEmpty()
        && Object.TryGetNumberField(TEXT("server_port"), Out.ServerPort)
        && Out.ServerPort >= 1 && Out.ServerPort <= 65535
        && Object.TryGetStringField(TEXT("connect_token"), Out.ConnectTokenHex)
        && Object.TryGetStringField(TEXT("map_crc64"), Out.MapCrc64Hex)
        && Object.TryGetNumberField(TEXT("slot_id"), Out.SlotId) && Out.SlotId >= 0 && Out.SlotId < 64
        && Object.TryGetNumberField(TEXT("assigned_weapon"), Out.AssignedWeapon)
        && BfContentCatalog::FindWeapon(Out.AssignedWeapon);
}

// 单局记录和生涯汇总共用这一组计数字段。用 TryGet 检查字段是否存在且可读，不把字段缺失误当作该玩家得了零分。
bool ReadStats(const FJsonObject& Object, FBfLobbyStats& Out)
{
    return Object.TryGetNumberField(TEXT("kills"), Out.Kills)
        && Object.TryGetNumberField(TEXT("deaths"), Out.Deaths)
        && Object.TryGetNumberField(TEXT("headshots"), Out.Headshots)
        && Object.TryGetNumberField(TEXT("captures"), Out.Captures)
        && Object.TryGetNumberField(TEXT("buildings_broken"), Out.BuildingsBroken);
}

// 历史中的每项代表一场已结算对局。除个人计数外还读取队伍、胜负、以模拟步数计的时长及结束时间，以便菜单按场展示。
bool ReadMatch(const FJsonObject& Object, FBfLobbyHistoryItem& Out)
{
    Object.TryGetStringField(TEXT("mode_id"), Out.ModeId);
    return ReadStats(Object, Out)
        && Object.TryGetStringField(TEXT("match_id"), Out.MatchId)
        && Object.TryGetStringField(TEXT("map_name"), Out.MapName)
        && Object.TryGetStringField(TEXT("map_crc64"), Out.MapCrc64Hex)
        && Object.TryGetNumberField(TEXT("winner_team"), Out.WinnerTeam)
        && Object.TryGetNumberField(TEXT("player_team"), Out.PlayerTeam)
        && Object.TryGetBoolField(TEXT("won"), Out.bWon)
        && Object.TryGetNumberField(TEXT("duration_ticks"), Out.DurationTicks)
        && Object.TryGetNumberField(TEXT("finished_at"), Out.FinishedAt)
        && Object.TryGetNumberField(TEXT("slot_id"), Out.SlotId);
}

// 公开房间摘要可以填入直连地址，但不能代替玩家自己的入场票据。
bool ReadRoom(const FJsonObject& Object, FBfLobbyRoom& Out)
{
    Object.TryGetStringField(TEXT("mode_id"), Out.ModeId);
    Object.TryGetStringField(TEXT("server_ip"), Out.ServerIp);
    Object.TryGetStringField(TEXT("map_crc64"), Out.MapCrc64Hex);
    Object.TryGetNumberField(TEXT("max_players"), Out.MaxPlayers);
    return Object.TryGetStringField(TEXT("match_id"), Out.MatchId)
        && Object.TryGetStringField(TEXT("map_name"), Out.MapName)
        && Object.TryGetNumberField(TEXT("port"), Out.Port) && Out.Port > 0 && Out.Port <= 65535
        && Object.TryGetNumberField(TEXT("humans"), Out.Humans)
        && Object.TryGetNumberField(TEXT("bots"), Out.Bots);
}

// 排行榜同样包含五项战绩，名次和击杀死亡比使用平台计算的结果。
bool ReadLeader(const FJsonObject& Object, FBfLobbyLeader& Out)
{
    return ReadStats(Object, Out)
        && Object.TryGetNumberField(TEXT("rank"), Out.Rank)
        && Object.TryGetNumberField(TEXT("user_id"), Out.UserId)
        && Object.TryGetStringField(TEXT("username"), Out.Username)
        && Object.TryGetNumberField(TEXT("matches"), Out.Matches)
        && Object.TryGetNumberField(TEXT("wins"), Out.Wins)
        && Object.TryGetNumberField(TEXT("kd"), Out.Kd);
}

template <typename RowType>
// 房间表和赛果表共用这套数组读取流程，ReadRow 决定每一行的结构。先填临时数组，任何一行无效都保留上次列表，全部成功后才移动到 Rows。
bool ReadRows(const FJsonObject& Object, const TCHAR* Field, TArray<RowType>& Rows,
              bool (*ReadRow)(const FJsonObject&, RowType&))
{
    const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
    if (!Object.TryGetArrayField(Field, Values))
        return false;
    TArray<RowType> Result;
    Result.Reserve(Values->Num());
    for (const TSharedPtr<FJsonValue>& Value : *Values)
    {
        const TSharedPtr<FJsonObject>* Item = nullptr;
        if (!Value || !Value->TryGetObject(Item) || !Item || !Item->IsValid()
            || !ReadRow(**Item, Result.AddDefaulted_GetRef()))
            return false;
    }
    Rows = MoveTemp(Result);
    return true;
}
}

FString FBfLobbyTicket::DisplayStatus() const
{
    return Status.IsEmpty() ? FString(BfLanguage::Text(TEXT("未在排队"), TEXT("Queue idle"))) : LobbyStatus(Status);
}

#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS
// 用内存里的示例回复走与真实请求相同的解析函数。测试不用登录，也不会读写玩家数据库。
void BfVerifyLobbyData(FAutomationTestBase& Test)
{
    const auto& Gadgets = BfContentCatalog::GetGadgets();
    const auto& Perks = BfContentCatalog::GetPerks();
    if (!Test.TestTrue(TEXT("道具和技能各有四项"), Gadgets.Num() == 4 && Perks.Num() == 4)) return;
    for (int32 Index = 0; Index < 4; ++Index)
        Test.TestTrue(TEXT("道具按编号单选，技能使用不同的位"), Gadgets[Index].Value == Index &&
            Perks[Index].Value == (1 << Index));
    const auto& Modes = BfContentCatalog::GetModes();
    Test.TestTrue(TEXT("标准和快速征服可以分开选择"), Modes.Num() >= 2 &&
        BfContentCatalog::GetMode(TEXT("conquest_blitz")).Id == TEXT("conquest_blitz"));

    // 用旧字段先读一次，再补充新版字段，检查新旧房间都能展示。
    FJsonObject Row;
    Row.SetStringField(TEXT("match_id"), TEXT("pie-room"));
    Row.SetStringField(TEXT("map_name"), TEXT("proving_ground"));
    Row.SetNumberField(TEXT("port"), 27088);
    Row.SetNumberField(TEXT("humans"), 2);
    Row.SetNumberField(TEXT("bots"), 6);
    FBfLobbyRoom Room;
    Test.TestTrue(TEXT("旧房间可省略模式与地址"), ReadRoom(Row, Room) && Room.ModeId.IsEmpty());
    Row.SetStringField(TEXT("mode_id"), TEXT("conquest_blitz"));
    Row.SetStringField(TEXT("server_ip"), TEXT("game.invalid"));
    Row.SetNumberField(TEXT("max_players"), 64);
    Test.TestTrue(TEXT("新版房间保留模式、地址与上限"), ReadRoom(Row, Room) &&
        Room.ModeId == TEXT("conquest_blitz") && Room.ServerIp == TEXT("game.invalid") && Room.MaxPlayers == 64);
    Row.SetStringField(TEXT("status"), TEXT("ready"));
    Row.SetNumberField(TEXT("server_port"), Room.Port);
    Row.SetNumberField(TEXT("slot_id"), 2);
    Row.SetNumberField(TEXT("assigned_weapon"), 4);
    Row.SetStringField(TEXT("map_crc64"), TEXT("fedcba9876543210"));
    Row.SetStringField(TEXT("connect_token"), TEXT("123456789abcdeff"));
    Row.SetNumberField(TEXT("gadget_id"), Gadgets[3].Value);
    Row.SetNumberField(TEXT("perk_flags"), Perks[0].Value | Perks[3].Value);
    FBfLobbyTicket Ticket;
    Test.TestTrue(TEXT("就绪票据携带模式、道具和组合技能"), ReadTicket(Row, Ticket) && Ticket.HoldsRoom() &&
        Ticket.ModeId == Room.ModeId && Ticket.GadgetId == 3 && Ticket.PerkFlags == 9);
    Row.SetStringField(TEXT("status"), TEXT("idle"));
    Test.TestTrue(TEXT("离开匹配后不再占用房间"), ReadTicket(Row, Ticket) && !Ticket.HoldsRoom());

    TSharedPtr<FJsonObject> Response;
    const FString Json = TEXT(R"({"players":[{"rank":1,"user_id":7,"username":"七号","matches":2,"wins":1,"kills":5,"deaths":2,"kd":2.5,"headshots":1,"captures":3,"buildings_broken":1}]})");
    TArray<FBfLobbyLeader> Leaders;
    Test.TestTrue(TEXT("全服榜单保留中文名、名次与小数战绩"),
        FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Response) && Response &&
        ReadRows(*Response, TEXT("players"), Leaders, ReadLeader) && Leaders.Num() == 1 &&
        Leaders[0].Username == TEXT("七号") && Leaders[0].Rank == 1 && Leaders[0].Kd == 2.5);
}
#endif

FString FBfLobbyState::DisplayStatus() const
{
    return LobbyStatus(Status);
}

FString FBfLobbyState::DisplayError() const
{
    const FString Reason = LobbyError(Error);
    return HttpErrorCode ? FString::Printf(TEXT("HTTP %d  %s"), HttpErrorCode, *Reason) : Reason;
}

void FBfLobbyClient::SetError(FString Reason, int32 HttpCode)
{
    if (HttpCode && Reason.IsEmpty()) Reason = TEXT("Platform request failed.");
    State.HttpErrorCode = HttpCode;
    State.Error = MoveTemp(Reason);
    if (!State.Error.IsEmpty() && State.Status == TEXT("Signing in")) State.Status.Reset();
}

// 重登或切换平台时清掉旧账号、排队票和请求标识，并提高列表版本。旧 HTTP 回调即使较晚才抵达，也不能把上个账号的数据写回新页面。
void FBfLobbyClient::ResetSession()
{
    Active.Reset();
    State = FBfLobbyState();
    State.HistoryRevision = State.RoomRevision = State.LeaderboardRevision = ++NextId;
}

// 先去除两端空白和末尾斜线，再判断服务地址是否变化；同一地址多一个尾斜线不会触发登出，换到另一平台则清掉旧会话。
void FBfLobbyClient::SetServerUrl(const FString& Url)
{
    FString Normalized = Url.TrimStartAndEnd();
    while (Normalized.RemoveFromEnd(TEXT("/"))) {}
    if (!ServerUrl.Equals(Normalized, ESearchCase::CaseSensitive))
    {
        ResetSession();
        ServerUrl = MoveTemp(Normalized);
    }
}

// 由正在等待的请求推导按钮和轮询状态。入队、取消属于改变队列的操作；查票属于读操作，两者分开记录以避免重复发起。
void FBfLobbyClient::UpdateBusyFlags()
{
    State.bQueueBusy = Active.Contains(ECall::Enqueue) || Active.Contains(ECall::Cancel) || Active.Contains(ECall::Leave);
    State.bPollInFlight = Active.Contains(ECall::Poll);
}

// 平台调用的共同入口。同一类请求尚未结束时不再重复发起。公开列表无需发送会话令牌。
void FBfLobbyClient::Send(ECall Call, const TCHAR* Verb, const TCHAR* Path, TSharedPtr<FJsonObject> Body)
{
    check(IsInGameThread());
    if (Active.Contains(Call))
        return;
    if (!ServerUrl.StartsWith(TEXT("http://")) && !ServerUrl.StartsWith(TEXT("https://")))
    {
        SetError(TEXT("Enter an HTTP or HTTPS platform address."));
        return;
    }
    const bool bRequiresSession = Call != ECall::Login && Call != ECall::Rooms && Call != ECall::Leaderboard;
    if (bRequiresSession && !State.bLoggedIn)
    {
        SetError(TEXT("Log in to the platform first."));
        return;
    }

    const FHttpRequestRef Request = FHttpModule::Get().CreateRequest();
    // 回调也在游戏线程执行，才可直接更新菜单会读到的状态。请求本身是异步的，游戏帧不必阻塞等待网络响应。
    Request->SetDelegateThreadPolicy(EHttpRequestDelegateThreadPolicy::CompleteOnGameThread);
    Request->SetURL(ServerUrl + Path);
    Request->SetVerb(Verb);
    Request->SetHeader(TEXT("Accept"), TEXT("application/json"));
    if (bRequiresSession)
        Request->SetHeader(TEXT("Authorization"), TEXT("Bearer ") + State.SessionToken);
    if (Body)
    {
        FString Payload;
        if (!FJsonSerializer::Serialize(Body.ToSharedRef(), TJsonWriterFactory<>::Create(&Payload)))
        {
            SetError(TEXT("Could not encode the platform request."));
            return;
        }
        Request->SetHeader(TEXT("Content-Type"), TEXT("application/json"));
        Request->SetContentAsString(Payload);
    }
    const uint64 Id = ++NextId;
    Active.Add(Call, Id);
    UpdateBusyFlags();
    // 公开列表可能在后台自动刷新，不要用刷新覆盖刚发生的登录或匹配错误。
    if (Call != ECall::Rooms && Call != ECall::History && Call != ECall::Leaderboard)
        SetError();
    Request->OnProcessRequestComplete().BindLambda(
        [Weak = AsWeak(), Id, Call, bRequiresSession](FHttpRequestPtr, FHttpResponsePtr Response, bool bSuccess)
        {
            // 弱引用不会让已退出的菜单为等待网络而延长寿命。即使对象还在，也核对请求编号，以过滤取消、重新登录或更换服务器之前发出的旧响应。
            const auto Self = Weak.Pin();
            if (!Self || Self->Active.FindRef(Call) != Id)
                return;
            Self->Active.Remove(Call);
            Self->UpdateBusyFlags();
            if (!bSuccess || !Response)
            {
                Self->SetError(TEXT("Platform request failed. Check the server address and connection."));
                return;
            }
            TSharedPtr<FJsonObject> Object;
            const auto Reader = TJsonReaderFactory<>::Create(Response->GetContentAsString());
            const bool bParsed = FJsonSerializer::Deserialize(Reader, Object) && Object.IsValid();
            // 收到了响应仍分两层检查，先看 HTTP 状态，再看 JSON 是否符合该接口的数据格式。需要登录的请求返回 401 时，使旧会话失效。
            const int32 Code = Response->GetResponseCode();
            if (Code < 200 || Code >= 300)
            {
                // 旧版平台还没有全服榜单，其他大厅功能仍可照常使用。
                if (Call == ECall::Leaderboard && Code == 404) return;
                if (Code == 401 && bRequiresSession)
                    Self->ResetSession();
                FString Reason;
                if (bParsed)
                    Object->TryGetStringField(TEXT("error"), Reason);
                Self->SetError(MoveTemp(Reason), Code);
                return;
            }
            if (!bParsed || !Self->ApplyResponse(Call, *Object))
                Self->SetError(TEXT("Unexpected platform response."));
        });
    // 网络模块连请求都未能启动时，不会有可依赖的正常回复。若这仍是当前请求，立刻清除忙标记，使按钮可以重试。
    if (!Request->ProcessRequest() && Active.FindRef(Call) == Id)
    {
        Active.Remove(Call);
        UpdateBusyFlags();
        SetError(TEXT("Could not start the platform request."));
    }
}

// 先结束旧会话，再把用户名和密码装入登录请求。只有 ApplyResponse 确认收到用户 ID、令牌和配装后，才将 bLoggedIn 置为真。
void FBfLobbyClient::Login(const FString& Url, const FString& Username, const FString& Password)
{
    SetServerUrl(Url);
    ResetSession();
    const auto Body = MakeShared<FJsonObject>();
    Body->SetStringField(TEXT("username"), Username);
    Body->SetStringField(TEXT("password"), Password);
    State.Status = TEXT("Signing in");
    Send(ECall::Login, TEXT("POST"), TEXT("/api/v1/auth/login"), Body);
}

void FBfLobbyClient::Logout()
{
    // 先让网络请求带上原令牌，再立即清除本地账号和所有旧回调。即使离线也能安全退出本机。
    if (State.bLoggedIn)
        Send(ECall::Logout, TEXT("POST"), TEXT("/api/v1/auth/logout"), MakeShared<FJsonObject>());
    ResetSession();
    State.Status = TEXT("Signed out");
}

// 以当前登录会话提交整份配装。界面可暂时选中另一件武器，但以平台返回的数据作为已保存值，避免把网络失败当成保存成功。
void FBfLobbyClient::SaveLoadout(int32 WeaponId, int32 GadgetId, int32 PerkFlags)
{
    const auto Body = MakeShared<FJsonObject>();
    Body->SetNumberField(TEXT("primary_weapon_id"), WeaponId);
    Body->SetNumberField(TEXT("gadget_id"), GadgetId);
    Body->SetNumberField(TEXT("perk_flags"), PerkFlags);
    Send(ECall::Loadout, TEXT("PUT"), TEXT("/api/v1/loadout"), Body);
}

// 真人门槛和补位机器人数一起决定排队策略。记录本地开始时间供界面显示等待时长，已经在排队或另有队列操作时避免重复入队。
void FBfLobbyClient::EnqueueMatchmaking(int32 MinHumans, int32 FillBots, const FString& MapId, const FString& ModeId)
{
    if (State.bQueueBusy || State.bQueued || State.Ticket.HoldsRoom())
        return;
    if (Active.Contains(ECall::Loadout))
    {
        SetError(TEXT("Wait for the loadout to finish saving before entering matchmaking."));
        return;
    }
    // 登录时发出的旧查票请求不能覆盖新的入队结果。
    Active.Remove(ECall::Poll);
    UpdateBusyFlags();
    const auto Body = MakeShared<FJsonObject>();
    Body->SetNumberField(TEXT("min_human_players"), MinHumans);
    Body->SetNumberField(TEXT("fill_bots"), FillBots);
    // 平台用固定的英文编号匹配地图。切换界面语言不会改变请求内容。
    if (!MapId.IsEmpty()) Body->SetStringField(TEXT("map_id"), MapId);
    if (!ModeId.IsEmpty()) Body->SetStringField(TEXT("mode_id"), ModeId);
    State.QueueStartedAt = FPlatformTime::Seconds();
    Send(ECall::Enqueue, TEXT("POST"), TEXT("/api/v1/matchmaking/enqueue"), Body);
}

// 查询自己当前的匹配票据。入队或取消进行中先跳过；同类查票请求是否已在途，还会由 Send 再检查一次。
void FBfLobbyClient::PollTicket()
{
    if (!State.bQueueBusy)
        Send(ECall::Poll, TEXT("GET"), TEXT("/api/v1/matchmaking/ticket"));
}

// 发出取消请求前让旧查票请求的编号失效，以免旧回复将刚取消的界面重新变为排队中。
void FBfLobbyClient::CancelMatchmaking()
{
    if (State.bQueueBusy)
        return;
    Active.Remove(ECall::Poll);
    UpdateBusyFlags();
    Send(ECall::Cancel, TEXT("POST"), TEXT("/api/v1/matchmaking/cancel"), MakeShared<FJsonObject>());
}

// 取消排队只能撤回尚未分配的请求。已分到房间时必须主动放弃旧票才能重新匹配。
void FBfLobbyClient::LeaveMatch()
{
    if (State.bQueueBusy || !State.bLoggedIn) return;
    Active.Remove(ECall::Poll);
    UpdateBusyFlags();
    Send(ECall::Leave, TEXT("POST"), TEXT("/api/v1/matchmaking/leave"), MakeShared<FJsonObject>());
}

// 登录和换页共用刷新逻辑。游客只看公开列表，个人历史需要会话令牌。
void FBfLobbyClient::RefreshLists()
{
    FetchRooms();
    FetchLeaderboard();
    if (State.bLoggedIn) FetchHistory();
}

void FBfLobbyClient::FetchLeaderboard()
{
    Send(ECall::Leaderboard, TEXT("GET"), TEXT("/api/v1/leaderboard?sort=kills&limit=20"));
}

// 异步读取当前账号的对局记录，菜单从稍后更新的大厅状态中取列表，因此按下刷新时不会立刻返回比赛数据。
void FBfLobbyClient::FetchHistory()
{
    Send(ECall::History, TEXT("GET"), TEXT("/api/v1/profile/history"));
}

// 房间浏览页用这个 GET 请求刷新可见房间；调用本身不会创建房间或替玩家加入。
void FBfLobbyClient::FetchRooms()
{
    Send(ECall::Rooms, TEXT("GET"), TEXT("/api/v1/rooms"));
}

// 按最初的请求类型解释回复。登录更新身份、匹配操作共用一份票据结构、战绩与房间列表各自提高版本号，让界面知道何时刷新。
bool FBfLobbyClient::ApplyResponse(ECall Call, const FJsonObject& Object)
{
    switch (Call)
    {
    case ECall::Login:
    {
        // 先在临时变量里读出用户编号、会话令牌和配装，三项都合法才将客户端标为已登录。随后的轮询用来找回平台尚未结束的排队状态。
        const TSharedPtr<FJsonObject>* Loadout = nullptr;
        FBfLobbyLoadout Equipment;
        int64 UserId = 0;
        FString Token;
        if (!Object.TryGetNumberField(TEXT("user_id"), UserId) || UserId <= 0
            || !Object.TryGetStringField(TEXT("session_token"), Token) || Token.IsEmpty()
            || !Object.TryGetObjectField(TEXT("loadout"), Loadout) || !Loadout || !Loadout->IsValid()
            || !ReadLoadout(**Loadout, Equipment))
            return false;
        State.UserId = UserId;
        State.SessionToken = MoveTemp(Token);
        State.Loadout = Equipment;
        State.bLoggedIn = true;
        State.Status = TEXT("Signed in");
        // 登录后恢复原有排队状态，同时取得各页的最新数据。
        PollTicket();
        RefreshLists();
        return true;
    }
    case ECall::Logout:
        return true;
    case ECall::Loadout:
    {
        FBfLobbyLoadout Equipment;
        if (!ReadLoadout(Object, Equipment))
            return false;
        State.Loadout = Equipment;
        SetError();
        State.Status = TEXT("Loadout saved");
        return true;
    }
    case ECall::Enqueue:
    case ECall::Poll:
    case ECall::Cancel:
    case ECall::Leave:
    {
        FBfLobbyTicket Ticket;
        if (!ReadTicket(Object, Ticket))
            return false;
        // 取消请求与平台凑齐人员开房可能同时发生。若原先在排队且取消返回 idle，重新查一次当前票据，免得错过刚分配的房间。
        if (Call == ECall::Cancel && Ticket.Status == TEXT("idle") && State.bQueued)
        {
            PollTicket();
            return true;
        }
        // 队列计时用本机的单调时钟。首次拿到 queued 时记下起点，后续轮询只更新票据和状态，菜单用同一起点显示已等待的时长。
        if (Ticket.Status == TEXT("queued") && State.QueueStartedAt <= 0)
            State.QueueStartedAt = FPlatformTime::Seconds();
        State.Ticket = MoveTemp(Ticket);
        State.bQueued = State.Ticket.Status == TEXT("queued");
        if (!State.bQueued) State.QueueStartedAt = 0;
        State.Status = State.Ticket.Status;
        FString Reason;
        if (Object.TryGetStringField(TEXT("error"), Reason)) SetError(MoveTemp(Reason));
        return true;
    }
    case ECall::History:
    {
        // 战绩页同时需要生涯汇总和逐场记录。解析成功后才更新版本号，菜单据此重建列表。下面房间列表也用自己的版本号通知界面刷新。
        const TSharedPtr<FJsonObject>* Summary = nullptr;
        FBfLobbyCareer Career;
        if (!Object.TryGetObjectField(TEXT("career"), Summary) || !Summary || !Summary->IsValid()
            || !ReadStats(**Summary, Career)
            || !(*Summary)->TryGetNumberField(TEXT("matches"), Career.Matches)
            || !(*Summary)->TryGetNumberField(TEXT("wins"), Career.Wins)
            || !ReadRows(Object, TEXT("matches"), State.History, ReadMatch))
            return false;
        State.Career = Career;
        State.HistoryRevision = ++NextId;
        return true;
    }
    case ECall::Leaderboard:
    {
        if (!ReadRows(Object, TEXT("players"), State.Leaderboard, ReadLeader)) return false;
        State.LeaderboardRevision = ++NextId;
        return true;
    }
    case ECall::Rooms:
    {
        int32 QueuedPlayers = 0;
        if (!Object.TryGetNumberField(TEXT("queued_players"), QueuedPlayers)
            || !ReadRows(Object, TEXT("active_rooms"), State.Rooms, ReadRoom))
            return false;
        State.QueuedPlayers = QueuedPlayers;
        // 老平台的房间摘要只有端口，默认用提供该列表的主机地址。
        for (FBfLobbyRoom& Room : State.Rooms)
            if (Room.ServerIp.IsEmpty()) Room.ServerIp = FGenericPlatformHttp::GetUrlDomain(ServerUrl);
        State.RoomRevision = ++NextId;
        return true;
    }
    }
    return false;
}
