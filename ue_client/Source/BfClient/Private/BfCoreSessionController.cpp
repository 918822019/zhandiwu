#include "BfCoreSessionController.h"
#include "BfContentCatalog.h"
#include "BfFirstPersonPawn.h"
#include "BfLanguage.h"
#include "Containers/StringConv.h"
#include "GameFramework/PlayerController.h"
#include "HAL/PlatformTime.h"
#include "InputCoreTypes.h"
#include "Misc/Char.h"
#include "Misc/CString.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

namespace {
// 大厅票据在 JSON 中用十六进制字符串传递令牌和地图校验值。去掉可选的 0x 前缀后，必须恰好剩下 1 至 16 位合法数字，才能转成无符号 64 位值。
bool ParseTicketHex(const FString& Text, uint64& Value)
{
    const int32 Start = Text.StartsWith(TEXT("0x"), ESearchCase::IgnoreCase) ? 2 : 0;
    const int32 Digits = Text.Len() - Start;
    if (Digits < 1 || Digits > 16) return false;
    for (int32 Index = Start; Index < Text.Len(); ++Index)
        if (!FChar::IsHexDigit(Text[Index])) return false;
    Value = FCString::Strtoui64(*Text + Start, nullptr, 16);
    return true;
}

// 同一张地图可能有两份文件。单机优先用新版，联机必须精确匹配服务器给的校验值。
FString MapFile(const FBfMapEntry& Entry, const FString& Crc = FString())
{
    if (!Entry.SmapV2Path.IsEmpty() && (Crc.IsEmpty() || Entry.Crc64V2.Equals(Crc, ESearchCase::IgnoreCase))) {
        const FString Path = BfContentCatalog::ResolveCookedFile(Entry.SmapV2Path);
        if (!Path.IsEmpty()) return Path;
    }
    if (!Entry.LegacyV1Path.IsEmpty() && (Crc.IsEmpty() || Entry.Crc64V1.Equals(Crc, ESearchCase::IgnoreCase)))
        return BfContentCatalog::ResolveCookedFile(Entry.LegacyV1Path);
    return {};
}

FString CrcHex(uint64 Value)
{
    return FString::Printf(TEXT("%016llx"), static_cast<unsigned long long>(Value));
}
}

bool FBfCoreSessionController::Initialize(bool bStartLocalMatch)
{
    // 编辑器里可以指定自定义文件。路径为空时才按清单选择默认地图。
    FString& MapPath = Bindings.MapPath;
    int32& LocalSlot = Bindings.LocalSlot;
    const auto* DefaultEntry = MapPath.IsEmpty() ? BfContentCatalog::FindMap(BfContentCatalog::GetDefaultMapId()) : nullptr;
    if (DefaultEntry) MapPath = MapFile(*DefaultEntry);
    else if (!MapPath.IsEmpty()) MapPath = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), MapPath);
    if (MapPath.IsEmpty() || !FFileHelper::LoadFileToArray(MapBytes, *MapPath)) {
        UE_LOG(LogTemp, Error, TEXT("Cannot read core map: %s"), *MapPath);
        return false;
    }
    LocalSlot = FMath::Clamp(LocalSlot, 0, SIM_MAX_PLAYERS - 1);
    auto InitialCore = OpenCore(LocalSlot, MapBytes, MapPath);
    if (!InitialCore) {
        UE_LOG(LogTemp, Error, TEXT("Cannot load core C99 ABI from %s"), *Bindings.CoreDllPath);
        return false;
    }
    const auto* Entry = BfContentCatalog::FindMapByCrc(CrcHex(InitialCore->MapCrc64()));
    // 清单选出的文件必须属于该地图。设计者直接指定的自定义地图可以尚未加入清单。
    if (DefaultEntry && Entry != DefaultEntry) {
        UE_LOG(LogTemp, Error, TEXT("Default map CRC does not match the manifest: %s"), *MapPath);
        return false;
    }
    CurrentMapId = Entry ? Entry->MapId : FPaths::GetBaseFilename(MapPath);
    if ((bStartLocalMatch && !InitialCore->StartLocalMatch()) || !Bindings.BuildBattlefield(MapBytes)) {
        UE_LOG(LogTemp, Error, TEXT("Cannot initialize battlefield or local match: %s"), *MapPath);
        return false;
    }
    UseNewCore(MoveTemp(InitialCore), LocalSlot);
    bLocalSession = bStartLocalMatch;
    Connection = bLocalSession ? EConnection::Local : EConnection::Offline;
    return true;
}

void FBfCoreSessionController::QueueSnapshot(const SimWorldSnapshot& Snapshot)
{
    check(IsInGameThread());
    // 外部快照只缓存最新一份；下一次 Tick 传给核心后会清除标记。这里不负责收包或重发。
    PendingSnapshot = Snapshot;
    bHasSnapshot = true;
}

// 宿主已建立网络会话时，可交给核心一组收发回调。回调引用的会话由宿主管理，并须在核心使用期间保持有效。
bool FBfCoreSessionController::AttachCoreNetwork(const SimClientNetHooks& Hooks)
{
    check(IsInGameThread());
    if (!Core || !Core->AttachNetwork(Hooks)) return false;
    bLocalSession = false;
    Connection = EConnection::External;
    return true;
}

// UE 字符串在此临时转换为 UTF-8 主机名，交给核心建立独立 UDP 连接。不要把临时转换缓冲区的地址缓存下来。
bool FBfCoreSessionController::ConnectCoreUdp(const FString& Host, uint16 Port, uint64 Token)
{
    check(IsInGameThread());
    FTCHARToUTF8 HostUtf8(*Host);
    if (!Core || !Core->ConnectUdp(HostUtf8.Get(), Port, Token)) return false;
    SetUdpEndpoint(Host, Port);
    return true;
}

// 给指定槽位创建候选核心，使用缓存的地图字节和独立的 DLL 副本。成功时把唯一所有权交给调用方，失败则返回空指针，导演仍持有原来的核心。
TUniquePtr<bf::shell::BfShellCoreBridge> FBfCoreSessionController::OpenCore(
    int32 Slot, const TArray<uint8>& Bytes, const FString& Path) const
{
    const FString Dll = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Bindings.CoreDllPath);
    const FString Shadow = FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("BfCoreShadows"));
    auto Candidate = MakeUnique<bf::shell::BfShellCoreBridge>();
    if (!Candidate->Open(std::filesystem::path(*Dll), std::filesystem::path(*Shadow),
                         static_cast<uint8>(Slot), Bytes.GetData(), static_cast<size_t>(Bytes.Num()),
                         std::filesystem::path(*Path))) return nullptr;
    // 联机和单机都要在第一步预测之前装入同一份数据。旧 DLL 没有目录查询接口。
    const FString Pack = BfContentCatalog::ResolveCookedFile(TEXT("weapons.simwep"));
    if (Candidate->WeaponCount() && !Pack.IsEmpty()) {
        TArray<uint8> Weapons;
        if (!FFileHelper::LoadFileToArray(Weapons, *Pack) ||
            !Candidate->LoadWeapons(Weapons.GetData(), Weapons.Num())) return nullptr;
    }
    return Candidate;
}

// 只在切换核心时跨 DLL 取一次数据。HUD 每帧直接读这里的副本。
void FBfCoreSessionController::CacheCoreInfo()
{
    if (!Core->GetMapInfo(MapInfo)) MapInfo = {};
    WeaponInfo.Reset();
    WeaponCount = FMath::Min<int32>(Core->WeaponCount(), SIM_MAX_WEAPONS);
    float FastestExplosive = 0.f;
    for (int32 Id = 0; Id < WeaponCount; ++Id) {
        SimWeaponInfo Info{};
        if (!Core->GetWeaponInfo(static_cast<uint8>(Id), Info)) break;
        WeaponInfo.Add(Info);
        if (Info.flags & SIM_WEAPON_FLAG_EXPLOSIVE)
            FastestExplosive = FMath::Max(FastestExplosive, Info.muzzle_speed_mps);
    }
    if (!WeaponCount) WeaponCount = SIM_WEAPON_ROCKET + 1;
    // 远端快照只给出弹迹首尾。按每秒 60 步换算当前目录中爆炸弹的最长步距，
    // 再给重力和位置量化留出余量。旧版核心查不到速度时使用原有火箭的数值。
    MaxExplosiveStepCm = (FastestExplosive > 0.f ? FastestExplosive : 85.f) * (100.f / 60.f) * 1.25f;
}

bool FBfCoreSessionController::GetWeaponInfo(int32 Id, SimWeaponInfo& Out) const
{
    if (!WeaponInfo.IsValidIndex(Id)) return false;
    Out = WeaponInfo[Id];
    return true;
}

bool FBfCoreSessionController::IsExplosive(int32 Id) const
{
    return WeaponInfo.IsValidIndex(Id)
        ? (WeaponInfo[Id].flags & SIM_WEAPON_FLAG_EXPLOSIVE) != 0 : Id == SIM_WEAPON_ROCKET;
}

// 候选实例准备好之后才转移所有权。清空旧输入、快照与渲染批次，递增代号；因此新一局不会重用上一局尚未显示的状态。
void FBfCoreSessionController::UseNewCore(TUniquePtr<bf::shell::BfShellCoreBridge> Candidate, int32 Slot)
{
    Core = MoveTemp(Candidate);
    CacheCoreInfo();
    // 每次换局先恢复地图的默认模式，避免继承上一张联机票据的模式。
    // 地图里的标识可能正好占满 64 字节，复制到多留一字节的缓冲区再读取。
    ANSICHAR Mode[sizeof(MapInfo.default_mode) + 1]{};
    FMemory::Memcpy(Mode, MapInfo.default_mode, sizeof(MapInfo.default_mode));
    CurrentModeId = UTF8_TO_TCHAR(Mode);
    if (CurrentModeId.IsEmpty()) CurrentModeId = BfContentCatalog::MapOrDefault(CurrentMapId).DefaultMode;
    ++CoreGeneration;
    bLocalSession = false;
    UdpEndpoint.Reset();
    ResetRound(Slot);
}

void FBfCoreSessionController::ResetRound(int32 Slot)
{
    Bindings.LocalSlot = Slot;
    AssignedWeaponId = AssignedGadgetId = 0;
    Input = {};
    Batcher.Reset();
    bHasSnapshot = false;
    // 清掉上局的输入和画面数据以后，再让场景隐藏旧模型。
    Bindings.ResetPresentation();
}

// 内部只保存连接状态，显示时再选中文或英文。切换语言不需要重新连接或等服务器再发消息。
FString FBfCoreSessionController::GetConnectionLabel() const
{
    using BfLanguage::Text;
    switch (Connection)
    {
        case EConnection::Local:
        case EConnection::LocalRestart:
        {
            const auto* Entry = BfContentCatalog::FindMap(CurrentMapId);
            FString Label = Text(TEXT("本地对局 · "), TEXT("Local / "));
            Label += Entry ? Entry->Name() : *CurrentMapId;
            if (Connection == EConnection::LocalRestart)
                Label += Text(TEXT("　核心已重载，对局已重开"), TEXT(" / round restarted after DLL reload"));
            return Label;
        }
        case EConnection::External: return Text(TEXT("外部网络连接"), TEXT("External transport"));
        case EConnection::Waiting: return Text(TEXT("正在等待 UDP 服务器响应　"), TEXT("Waiting for UDP server at ")) + UdpEndpoint;
        case EConnection::Connected: return Text(TEXT("UDP 已连接　"), TEXT("UDP / ")) + UdpEndpoint;
        case EConnection::TimedOut: return Text(TEXT("UDP 服务器暂未响应　"), TEXT("No recent UDP acknowledgement from ")) + UdpEndpoint;
        default: return Text(TEXT("离线"), TEXT("Offline"));
    }
}

// 保存要连接的地址并显示等待状态。此时只知道连接已发起，后续 Tick 收到非零输入确认号才更新为已接收服务器数据。
void FBfCoreSessionController::SetUdpEndpoint(const FString& Host, uint16 Port)
{
    bLocalSession = false;
    UdpEndpoint = FString::Printf(TEXT("%s:%u"), *Host, static_cast<uint32>(Port));
    Connection = EConnection::Waiting;
    LastUdpAck = 0;
    LastUdpAckTime = FPlatformTime::Seconds();
    bWarnedUdpSilence = false;
}

// 按分配的槽位准备一个新实例，再由它发起 UDP 连接。两步均成功才替换原对局；返回成功仍需等网络握手和首份确认到达。
bool FBfCoreSessionController::ConnectUdpAndReinit(const FString& Host, uint16 Port, uint64 Token, int32 AssignedSlot)
{
    check(IsInGameThread());
    if (!Core || Host.IsEmpty() || !Port || AssignedSlot < 0 || AssignedSlot >= SIM_MAX_PLAYERS) return false;
    auto Candidate = OpenCore(AssignedSlot, MapBytes, Bindings.MapPath);
    FTCHARToUTF8 HostUtf8(*Host);
    if (!Candidate || !Candidate->ConnectUdp(HostUtf8.Get(), Port, Token)) return false;
    UseNewCore(MoveTemp(Candidate), AssignedSlot);
    SetUdpEndpoint(Host, Port);
    return true;
}

// 先解析大厅票据并核对本地地图校验值、端口与装备编号。通过后才按票据里的槽号发起连接，保存已分配装备供本机界面读取。
bool FBfCoreSessionController::ConnectWithLobbyTicket(const FString& Host, int32 Port,
    const FString& ConnectTokenHex, const FString& MapCrc64Hex, int32 SlotId, int32 AssignedWeapon,
    const FString& ModeId, int32 GadgetId)
{
    check(IsInGameThread());
    uint64 Token, MapCrc;
    if (!Core || !ParseTicketHex(ConnectTokenHex, Token) || !ParseTicketHex(MapCrc64Hex, MapCrc) ||
        Host.IsEmpty() || Port < 1 || Port > MAX_uint16 || SlotId < 0 || SlotId >= SIM_MAX_PLAYERS ||
        AssignedWeapon < 0 || AssignedWeapon >= GetWeaponCount() || GadgetId < 0 || GadgetId > 3) return false;
    if (Core->MapCrc64() == MapCrc) {
        if (!ConnectUdpAndReinit(Host, static_cast<uint16>(Port), Token, SlotId)) return false;
    } else {
        // 先用新实例校验实际文件，再发起连接。不能拿同名但内容不同的地图加入对局。
        const FString Hex = CrcHex(MapCrc);
        const auto* Entry = BfContentCatalog::FindMapByCrc(Hex);
        if (!Entry) return false;
        const FString Path = MapFile(*Entry, Hex);
        TArray<uint8> Bytes;
        if (Path.IsEmpty() || !FFileHelper::LoadFileToArray(Bytes, *Path)) return false;
        auto Candidate = OpenCore(SlotId, Bytes, Path);
        FTCHARToUTF8 HostUtf8(*Host);
        if (!Candidate || Candidate->MapCrc64() != MapCrc ||
            !Candidate->ConnectUdp(HostUtf8.Get(), static_cast<uint16>(Port), Token) ||
            !ReplaceBattlefield(Entry->MapId, Path, MoveTemp(Bytes))) return false;
        UseNewCore(MoveTemp(Candidate), SlotId);
        SetUdpEndpoint(Host, static_cast<uint16>(Port));
    }
    AssignedWeaponId = AssignedWeapon;
    // 取服务器实际发回的编号。编辑中的配装草稿不影响本局的提示音和冷却条。
    AssignedGadgetId = GadgetId;
    // 只有接入新房间后才覆盖默认模式，校验失败时保留原来的界面数据。
    if (!ModeId.IsEmpty()) CurrentModeId = ModeId;
    return true;
}

bool FBfCoreSessionController::ReplaceBattlefield(const FString& MapId, const FString& Path, TArray<uint8>&& Bytes)
{
    // 旧地图字节保留到新布景完成。即使主题资源缺失，也能把原来的画面搭回来。
    if (!Bindings.BuildBattlefield(Bytes)) {
        if (!Bindings.BuildBattlefield(MapBytes))
            UE_LOG(LogTemp, Error, TEXT("Cannot restore battlefield %s"), *CurrentMapId);
        return false;
    }
    MapBytes = MoveTemp(Bytes);
    Bindings.MapPath = Path;
    CurrentMapId = MapId;
    return true;
}

bool FBfCoreSessionController::SwitchLocalMap(const FString& MapId)
{
    check(IsInGameThread());
    const auto* Entry = BfContentCatalog::FindMap(MapId);
    if (!Core || !Entry) return false;
    const FString Path = MapFile(*Entry);
    TArray<uint8> Bytes;
    if (Path.IsEmpty() || !FFileHelper::LoadFileToArray(Bytes, *Path)) return false;
    auto Candidate = OpenCore(0, Bytes, Path);
    if (!Candidate || BfContentCatalog::FindMapByCrc(CrcHex(Candidate->MapCrc64())) != Entry ||
        !Candidate->StartLocalMatch() ||
        !ReplaceBattlefield(Entry->MapId, Path, MoveTemp(Bytes))) return false;
    UseNewCore(MoveTemp(Candidate), 0);
    bLocalSession = true;
    Connection = EConnection::Local;
    return true;
}

bool FBfCoreSessionController::RestartLocalMatch()
{
    check(IsInGameThread());
    if (!Core) return false;
    if (bLocalSession && Core->ResetLocalMatch()) {
        ResetRound(0);
        Connection = EConnection::Local;
        return true;
    }
    return RebuildLocalMatch();
}

// 新核心必须能正常开局，才可以让它接替正在运行的核心。
bool FBfCoreSessionController::RebuildLocalMatch()
{
    auto Candidate = OpenCore(0, MapBytes, Bindings.MapPath);
    if (!Candidate || !Candidate->StartLocalMatch()) return false;
    UseNewCore(MoveTemp(Candidate), 0);
    bLocalSession = true;
    Connection = EConnection::Local;
    return true;
}

// 先尝试让桥接层保留客户端状态并重载 DLL。本地权威世界无法完整序列化，因此本地模式失败时改为重新开一局，同时记录此次操作总耗时。
bool FBfCoreSessionController::ReloadCore()
{
    check(IsInGameThread());
    if (!Core) return false;
    const double Start = FPlatformTime::Seconds();
    bool bReloaded = Core->Reload();
    if (bReloaded) {
        CacheCoreInfo();
        ++CoreGeneration;
    } else if (bLocalSession) {
        bReloaded = RebuildLocalMatch();
        if (bReloaded) Connection = EConnection::LocalRestart;
    }
    LastReloadMs = (FPlatformTime::Seconds() - Start) * 1000.0;
    return bReloaded;
}

// Pawn 或蓝图提交角度、移动轴和按钮时，只更新下一次传入核心的输入字段，实际推进在导演 Tick 中发生。
void FBfCoreSessionController::SetLocalInput(float YawDegrees, float PitchDegrees,
                                           float Forward, float Right, int32 Buttons)
{
    Input = bf::shell::BfInputQuantizer::Quantize(YawDegrees, PitchDegrees, Forward, Right,
                                                   static_cast<uint16>(Buttons));
}

// 这是可选的导演输入路径。默认关卡走 BfFirstPersonPawn::Tick；两处对右键的用途不同，阅读按键时要先确认启用了哪条路径。
void FBfCoreSessionController::ReadInput(const APlayerController& Controller, float MouseSensitivity)
{
    float DX = 0, DY = 0;
    Controller.GetInputMouseDelta(DX, DY);
    Yaw = FMath::Fmod(Yaw + DX * MouseSensitivity, 360.0f);
    Pitch = FMath::Clamp(Pitch + DY * MouseSensitivity, -89.0f, 89.0f);
    const auto Down = [&Controller](FKey Key) { return Controller.IsInputKeyDown(Key) ? 1 : 0; };
    const float Forward = static_cast<float>(Down(EKeys::W) - Down(EKeys::S));
    const float Right = static_cast<float>(Down(EKeys::D) - Down(EKeys::A));
    uint16 Buttons = 0;
    if (Down(EKeys::SpaceBar)) Buttons |= SIM_BTN_JUMP;
    if (Down(EKeys::LeftControl)) Buttons |= SIM_BTN_CROUCH;
    if (Down(EKeys::LeftMouseButton)) Buttons |= SIM_BTN_FIRE_PRIMARY;
    if (Down(EKeys::G) || Down(EKeys::RightMouseButton)) Buttons |= SIM_BTN_FIRE_EXPLOSIVE;
    if (Down(EKeys::R)) Buttons |= SIM_BTN_RELOAD;
    if (Down(EKeys::LeftShift)) Buttons |= SIM_BTN_SPRINT;
    if (Down(EKeys::C)) Buttons |= SIM_BTN_SLIDE;
    if (Down(EKeys::Q)) Buttons |= SIM_BTN_SQUAD_SWAP;
    // 无 Pawn 的关卡也复用同一套数字键和五位编号。
    Buttons |= ABfFirstPersonPawn::ReadWeaponButtons(Controller, GetWeaponCount());
    SetLocalInput(Yaw, Pitch, Forward, Right, Buttons);
}

FBfCoreSessionController::ETickResult FBfCoreSessionController::TickAndBatchFrame(
    float DeltaSeconds, const APlayerController* PC, const ABfFirstPersonPawn* Pawn,
    bool bReadLocalInput, float MouseSensitivity)
{
    if (!Core) return ETickResult::NoFrame;
    const APawn* ControlledPawn = PC ? PC->GetPawn() : nullptr;
    // 这里的 & 表示引用，同一块内存会被下方的 Render 改写。
    // 现在读到的是上一帧的结算标志，Render 成功后 Present 看到的就是新一帧。
    const auto& Frame = Batcher.Frame();
    const bool bHasLocalPawn = PC && PC->IsLocalController() && ControlledPawn;
    const bool bLostPawn = bHadLocalPawn && !bHasLocalPawn;
    bHadLocalPawn = bHasLocalPawn;
    // 菜单接管输入或玩家离开时，主动清空动作。若只停止读取按键，上一帧的“向前走”会被重复提交。
    if ((Frame.has_hud && Frame.hud.match_over) || (Pawn && Pawn->IsMenuOpen()) ||
        (ControlledPawn && !ControlledPawn->InputEnabled()) || bLostPawn || (bReadLocalInput && !PC) ||
        (PC && (!PC->IsLocalController() || !PC->InputEnabled() ||
                PC->IsMoveInputIgnored() || PC->IsLookInputIgnored()))) {
        Input.move_forward_q7 = Input.move_right_q7 = 0;
        Input.button_mask = 0;
    } else if (bReadLocalInput && PC && !Pawn) {
        ReadInput(*PC, MouseSensitivity);
    }
    // 手动部署是持续的玩法选择。即使菜单清空了移动和点击，联网时也不能让核心自动切人或复活。
    // 这里还覆盖第一帧：导演比 Pawn 先更新，此时 Pawn 尚未来得及提交输入。
    if (Pawn) Input.button_mask |= SIM_BTN_MANUAL_DEPLOY;
    // 本地菜单显示首份快照后暂停模拟，仍允许调音。联机和外部快照继续更新。
    if (bLocalSession && (Connection == EConnection::Local || Connection == EConnection::LocalRestart) &&
        Pawn && Pawn->IsMenuOpen() && !bHasSnapshot && Frame.has_hud && Frame.last_ack_tick > 0) {
        return ETickResult::Paused;
    }
    // DeltaSeconds 是两次画面更新之间的秒数，随帧率变化。模拟步长由核心管理，这里一次索取本帧适合显示的结果。
    const bool bRendered = Batcher.Render(*Core, bHasSnapshot ? &PendingSnapshot : nullptr,
                                          DeltaSeconds, &Input);
    bHasSnapshot = false;
    if (!bRendered) return ETickResult::NoFrame;
    if (!UdpEndpoint.IsEmpty()) UpdateUdpAck(Frame);
    return ETickResult::Ready;
}

// 服务器确认了新输入，才刷新计时并接收可能变化的玩家槽号。五秒内没有进展就显示超时。
void FBfCoreSessionController::UpdateUdpAck(const bf::shell::BfFrame& Frame)
{
    const double Now = FPlatformTime::Seconds();
    if (Frame.last_ack_tick != LastUdpAck) {
        if (!LastUdpAck || bWarnedUdpSilence) Connection = EConnection::Connected;
        LastUdpAck = Frame.last_ack_tick;
        LastUdpAckTime = Now;
        bWarnedUdpSilence = false;
        if (Frame.has_hud) Bindings.LocalSlot = Frame.hud.local_slot_id;
    } else if (!bWarnedUdpSilence && Now - LastUdpAckTime > 5.0) {
        Connection = EConnection::TimedOut;
        bWarnedUdpSilence = true;
    }
}
