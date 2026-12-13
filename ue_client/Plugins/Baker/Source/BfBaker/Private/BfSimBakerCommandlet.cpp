#include "BfSimBakerCommandlet.h"
#include "Animation/AnimSequence.h"
#include "Animation/AnimData/IAnimationDataModel.h"
#include "Animation/Skeleton.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "FileHelpers.h"
#include "MeshDescription.h"
#include "StaticMeshAttributes.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "ReferenceSkeleton.h"
#include "baker_math_convert.hpp"
#include "building_support_solver.hpp"
#include "simmap_writer.hpp"
#include "simanim_writer.hpp"
#include <algorithm>
#include <cmath>
#include <map>

#if WITH_DEV_AUTOMATION_TESTS
#include "Engine/TargetPoint.h"
#include "Misc/AutomationTest.h"
#include "Misc/FileHelper.h"
#include "PreviewScene.h"
#endif

// 把离线烘焙器注册为编辑器模块。引擎加载它后，命令行才能找到下面的 Commandlet 类型并运行其 Main。
IMPLEMENT_MODULE(FDefaultModuleImpl, BfBaker)

namespace
{
namespace Baker = bf::baker;

// UE 字符串里的名字、标签和路径要交给共享 C++ 编码器，先复制成 UTF-8 字节串。两个重载分别接收字符指针与 FString。
std::string Utf8(const TCHAR* S) { return TCHAR_TO_UTF8(S); }
// 从 FString 取得引擎字符指针，复用上面的 UTF-8 转换；返回的 std::string 自己持有结果。
std::string Utf8(const FString& S) { return Utf8(*S); }
// 只把 FVector 的分量收窄为编码器使用的 float。换轴与厘米转米在后续 UeToSim 或网格烘焙函数完成，避免重复转换。
Baker::Vec3 ToVec(const FVector& V)
{
    return {static_cast<float>(V.X), static_cast<float>(V.Y), static_cast<float>(V.Z)};
}
// 标签是关卡设计者挂在 Actor 或组件上的短文本。比如 BfBuilding= 指定同一建筑的分组名。先按前缀取值，重复或空值会报告错误。
FString TagValue(const TArray<FName>& Tags, const TCHAR* Prefix)
{
    FString Result;
    for (const FName Tag : Tags)
    {
        FString Value = Tag.ToString();
        if (Value.StartsWith(Prefix, ESearchCase::CaseSensitive))
        {
            if (!Result.IsEmpty()) throw std::runtime_error("Duplicate tag: " + Utf8(Prefix));
            Result = Value.RightChop(FCString::Strlen(Prefix));
            if (Result.IsEmpty()) throw std::runtime_error("Empty tag: " + Utf8(Prefix));
        }
    }
    return Result;
}
// 在组件上找不到某个前缀时，才去所属 Actor 上查。比如整栋 Actor 可统一标 BfBuilding=Depot，某块网格也可单独指定自己的分组。
FString ComponentTag(const UStaticMeshComponent& C, const TCHAR* Prefix)
{
    FString Value = TagValue(C.ComponentTags, Prefix);
    return Value.IsEmpty() && C.GetOwner() ? TagValue(C.GetOwner()->Tags, Prefix) : Value;
}
// 缺省半径或地面高度可由调用者给默认值。若设计者显式填写了内容，就必须能解析成有限数值，否则中止导出并报告该标签。
float NumberTag(const FString& Text, float Default)
{
    if (Text.IsEmpty()) return Default;
    if (!Text.IsNumeric()) throw std::runtime_error("Non-numeric tag: " + Utf8(Text));
    const float Result = FCString::Atof(*Text);
    if (!FMath::IsFinite(Result)) throw std::runtime_error("Invalid numeric tag");
    return Result;
}

// 两版地图共用几何数据。只有 v2 在几何之后保存主题、模式和战术标记。
struct FMapOptions
{
    bool bV2 = false;
    FString MapName = TEXT("scene");
    Baker::MapV2Meta Meta{"rotterdam_harbor", "conquest_standard", {}};
};

FMapOptions ParseMapOptions(const FString& Params)
{
    FMapOptions Options;
    // 按完整字符串检查版本，避免把 2.1 等无效值截成整数 2。
    FString Value;
    if (FParse::Value(*Params, TEXT("SmapVersion="), Value, false))
    {
        if (Value != TEXT("1") && Value != TEXT("2"))
            throw std::runtime_error("-SmapVersion must be 1 or 2");
        Options.bV2 = Value == TEXT("2");
    }
    else if (FParse::Param(*Params, TEXT("SmapVersion")))
        throw std::runtime_error("-SmapVersion must be 1 or 2");
    if (FParse::Value(*Params, TEXT("MapName="), Value, false))
    {
        // 目录只由 -Out 决定，地图名不能把任一文件写到其他目录。
        if (Value.IsEmpty() || Value.EndsWith(TEXT(".")) || Value != Value.TrimStartAndEnd() ||
            Value != FPaths::GetCleanFilename(Value) || Value != FPaths::MakeValidFileName(Value) ||
            !FPaths::ValidatePath(Value))
            throw std::runtime_error("-MapName must be a file stem without a path");
        Options.MapName = Value;
    }
    if (FParse::Value(*Params, TEXT("ThemeId="), Value, false)) Options.Meta.theme_id = Utf8(Value);
    if (FParse::Value(*Params, TEXT("DefaultMode="), Value, false)) Options.Meta.default_mode = Utf8(Value);
    return Options;
}

// 两个版本都输出同名审阅文件。沿用 UE 的宽字符路径，避免中文地图名丢失。
void WriteMap(const Baker::Scene& Scene, const FMapOptions& Options, const std::filesystem::path& Dir)
{
    const auto MapFile = Dir / *(Options.MapName + TEXT(".simmap"));
    const auto ReviewFile = Dir / *(Options.MapName + TEXT(".json"));
    if (Options.bV2) Baker::WriteSimMapV2(Scene, Options.Meta, MapFile, ReviewFile);
    else Baker::WriteSimMap(Scene, MapFile, ReviewFile);
}

// 出生区和精确出生点共用队伍编号。逐字比较，避免把无效文本当成 0 队。
unsigned SpawnTeam(const FString& Value, const char* Tag)
{
    if (Value == TEXT("0")) return 0;
    if (Value == TEXT("1")) return 1;
    throw std::runtime_error(std::string(Tag) + " must be 0 or 1");
}

// 旧关卡用独立的 BfRadiusCm 标签。新写法把厘米半径放在冒号之后，省略时仍采用 600 厘米。
Baker::Flag ReadFlag(const FString& Value, const AActor& Actor, bool bV2)
{
    FString Name = Value;
    FString Radius = TagValue(Actor.Tags, TEXT("BfRadiusCm="));
    int32 Colon;
    // v1 中冒号可以是原名的一部分，只有 v2 将它解释为半径分隔符。
    if (bV2 && Value.FindChar(TEXT(':'), Colon))
    {
        if (!Radius.IsEmpty()) throw std::runtime_error("Duplicate BfFlag radius: " + Utf8(Value));
        Name = Value.Left(Colon);
        Radius = Value.Mid(Colon + 1);
        if (Name.IsEmpty() || Radius.IsEmpty()) throw std::runtime_error("Invalid BfFlag: " + Utf8(Value));
    }
    const float RadiusCm = NumberTag(Radius, 600.f);
    if (RadiusCm <= 0.f) throw std::runtime_error("BfFlag radius must be positive: " + Utf8(Value));
    return {Utf8(Name), Baker::UeToSim(ToVec(Actor.GetActorLocation())), RadiusCm * 0.01f};
}

// SMAP 只支持封闭凸体。拒绝凹形网格，避免自动补成凸包后堵住门洞。
// 输入一个静态网格和这次摆放的世界变换。逐面读取编辑器保存的源几何，检查有限性及顶点数，再交给共享烘焙器检查并生成凸形。
Baker::Geometry ExtractGeometry(UStaticMesh& Asset, const FTransform& World, const FString& Name)
{
    // LOD0 是这份网格的第一级细节。按三角形取出顶点，乘组件的世界变换，就能把局部模型坐标放到关卡的真实位置。
    const FMeshDescription* Description = Asset.GetMeshDescription(0);
    if (!Description) throw std::runtime_error("No editable LOD0 mesh: " + Utf8(Name));
    const FStaticMeshConstAttributes Attributes(*Description);
    const auto Positions = Attributes.GetVertexPositions();
    Baker::Mesh Source;
    for (const FTriangleID Id : Description->Triangles().GetElementIDs())
    {
        Baker::Triangle Tri{};
        const auto VertexIds = Description->GetTriangleVertices(Id);
        for (int32 J = 0; J < 3; ++J)
        {
            const FVector Position = World.TransformPosition(FVector(Positions[VertexIds[J]]));
            const auto P = ToVec(Position);
            if (!Baker::Finite(P)) throw std::runtime_error("Non-finite mesh position: " + Utf8(Name));
            // 纹理接缝可能让多个顶点占同一位置。把足够接近的顶点合并为同一个索引，再检查模拟地图能表示的顶点数量。
            auto It = std::find_if(Source.vertices.begin(), Source.vertices.end(), [&](Baker::Vec3 Q) {
                const auto Delta = P-Q;
                return Baker::Dot(Delta, Delta) < 0.0001f; // 合并距离小于 0.01 厘米的顶点。
            });
            if (It == Source.vertices.end())
            {
                Tri[J] = static_cast<uint32>(Source.vertices.size());
                Source.vertices.push_back(P);
                if (Source.vertices.size() > 32)
                    throw std::runtime_error("SMAP convex piece exceeds 32 welded verts: " + Utf8(Name));
            }
            else Tri[J] = static_cast<uint32>(It - Source.vertices.begin());
        }
        // 三角形按三个顶点的先后顺序区分正反面。负行列式表示世界变换带有镜像，交换后两个顶点可恢复输入网格原有的绕序。
        if (World.GetDeterminant() < 0) std::swap(Tri[1], Tri[2]);
        Source.triangles.push_back(Tri);
    }
    try { return Baker::BakeHull(Utf8(Name), Source); }
    catch (const std::exception& E) { throw std::runtime_error(Utf8(Name) + ": " + E.what()); }
}

// 遍历关卡 Actor，分别收集旗点、出生区和有碰撞的几何。组件的分组和排序会决定服务器所读地图中的建筑编号与块序号。
Baker::Scene ExtractWorld(UWorld& World, FMapOptions& Options)
{
    Baker::Scene Scene;
    TArray<UStaticMeshComponent*> Components;
    for (TActorIterator<AActor> It(&World); It; ++It)
    {
        AActor* Actor = *It;
        if (Actor->ActorHasTag(TEXT("BfSkip"))) continue;
        const FString Flag = TagValue(Actor->Tags, TEXT("BfFlag="));
        const FString Spawn = TagValue(Actor->Tags, TEXT("BfSpawn="));
        const FString LocalSpawn = Options.bV2 ? TagValue(Actor->Tags, TEXT("BfLocalSpawn=")) : FString();
        if (!Flag.IsEmpty()) Scene.flags.push_back(ReadFlag(Flag, *Actor, Options.bV2));
        if (!Spawn.IsEmpty())
        {
            FVector Origin, Extent;
            Actor->GetActorBounds(false, Origin, Extent);
            if (Extent.GetMin() <= 0) Extent = FVector(350,350,100);
            Scene.spawns.push_back({SpawnTeam(Spawn, "BfSpawn"),
                Baker::UeToSim(ToVec(Actor->GetActorLocation())), Baker::UeToSim(ToVec(Extent))});
        }
        // 精确出生点只取位置，不使用包围盒。同队玩家按关卡中的标记顺序依次分配。
        if (!LocalSpawn.IsEmpty())
            Options.Meta.local_spawns.push_back({SpawnTeam(LocalSpawn, "BfLocalSpawn"),
                Baker::UeToSim(ToVec(Actor->GetActorLocation()))});
        // 旗点和出生点是记录位置、范围的关卡标记，提取元数据后跳过几何。普通网格再按是否启用碰撞和 BfSkip 标签筛选。
        if (!Flag.IsEmpty() || !Spawn.IsEmpty() || !LocalSpawn.IsEmpty()) continue;
        TInlineComponentArray<UStaticMeshComponent*> Meshes(Actor);
        for (UStaticMeshComponent* C : Meshes)
        {
            if (!C || !C->GetStaticMesh() || C->ComponentHasTag(TEXT("BfSkip")) ||
                C->GetCollisionEnabled() == ECollisionEnabled::NoCollision) continue;
            Components.Add(C);
        }
    }
    // 先按对象路径排序，再依次读取实例。这样相同输入重复烘焙时，建筑中各块墙可得到稳定的顺序和存活位。
    Components.Sort([](const UStaticMeshComponent& A, const UStaticMeshComponent& B) {
        return A.GetPathName() < B.GetPathName();
    });
    std::map<std::string, Baker::Building> Buildings;
    for (UStaticMeshComponent* C : Components)
    {
        // 没有 BfBuilding 分组的物件进入固定场景几何；同组的部件聚成可破坏建筑，并且必须使用一致的地面高度。
        const FString Group = ComponentTag(*C, TEXT("BfBuilding="));
        const float Ground = NumberTag(ComponentTag(*C, TEXT("BfGroundCm=")), 0.0f) * 0.01f;
        auto Add = [&](const FTransform& Transform, const FString& Name)
        {
            auto Geometry = ExtractGeometry(*C->GetStaticMesh(), Transform, Name);
            if (Group.IsEmpty()) Scene.statics.push_back(std::move(Geometry));
            else
            {
                const auto Key = Utf8(Group);
                auto [It, Inserted] = Buildings.try_emplace(Key, Baker::Building{Key, Ground, {}});
                if (!Inserted && std::abs(It->second.ground_y - Ground) > 1e-5f)
                    throw std::runtime_error("Conflicting foundation heights for " + Key);
                It->second.pieces.push_back(std::move(Geometry));
            }
        };
        if (auto* Instances = Cast<UInstancedStaticMeshComponent>(C))
        {
            for (int32 Index=0; Index<Instances->GetInstanceCount(); ++Index)
            {
                FTransform Xform;
                // 实例化网格允许同一资产在不同位置出现多次。这里取第 Index 个实例的世界变换，给每个位置各烘焙一份几何，防止多个实例叠在同一点。
                if (!Instances->GetInstanceTransform(Index, Xform, true))
                    throw std::runtime_error("Cannot read instance transform");
                Add(Xform, C->GetPathName() + FString::Printf(TEXT("#%08d"), Index));
            }
        }
        else Add(C->GetComponentTransform(), C->GetPathName());
    }
    // 对每个建筑先按墙块求轴对齐包围盒，再检查它们是否能组成可由地基支撑的结构，失败时让导出在写盘前中止。
    for (auto& Pair : Buildings)
    {
        std::vector<Baker::Aabb> Bounds;
        for (const auto& G : Pair.second.pieces) Bounds.push_back(Baker::Bounds(G.mesh.vertices));
        Baker::SolveSupport(Bounds, Pair.second.ground_y);
        Scene.buildings.push_back(std::move(Pair.second));
    }
    std::sort(Scene.flags.begin(), Scene.flags.end(), [](const auto& A, const auto& B){ return A.name<B.name; });
    std::sort(Scene.spawns.begin(), Scene.spawns.end(), [](const auto& A, const auto& B){ return A.team<B.team; });
    return Scene;
}

// 动作需要兼容 Manny 的骨架，根骨骼位于地面，每段最多一秒。缺少必需骨骼时拒绝导出。
// 输入一个非叠加动作序列（有自己的完整姿态）。烘焙时采样骨骼得到紧凑的姿势列表，游戏服务器读这些预计算数据即可，无需启动 UE。
std::vector<Baker::Pose> SampleSequence(UAnimSequence& Sequence)
{
    if (!Sequence.GetSkeleton() || !Sequence.GetDataModel() || Sequence.IsValidAdditive())
        throw std::runtime_error("Expected a non-additive source animation with skeleton");
    const auto& Ref = Sequence.GetSkeleton()->GetReferenceSkeleton();
    const auto* Model = Sequence.GetDataModel();
    TArray<FName> Tracks;
    Model->GetBoneTrackNames(Tracks);
    auto Bone = [&](const TCHAR* Name)
    {
        const int32 I = Ref.FindBoneIndex(FName(Name));
        if (I == INDEX_NONE) throw std::runtime_error("Missing required bone: " + Utf8(Name));
        return I;
    };
    struct Pair { int32 A, B; float Radius; };
    // 动画数据只需每帧的简化碰撞体。用一对骨骼位置确定一条线段，配上半径即得到胶囊体，可供核心按动作和帧号查表。
    const std::array<Pair,10> Pairs{{
        {Bone(TEXT("head")), Bone(TEXT("neck_01")), 12.5f},
        {Bone(TEXT("pelvis")), Bone(TEXT("neck_01")), 18.5f},
        {Bone(TEXT("upperarm_l")), Bone(TEXT("lowerarm_l")), 7.6f},
        {Bone(TEXT("upperarm_r")), Bone(TEXT("lowerarm_r")), 7.6f},
        {Bone(TEXT("lowerarm_l")), Bone(TEXT("hand_l")), 6.5f},
        {Bone(TEXT("lowerarm_r")), Bone(TEXT("hand_r")), 6.5f},
        {Bone(TEXT("thigh_l")), Bone(TEXT("calf_l")), 9.8f},
        {Bone(TEXT("thigh_r")), Bone(TEXT("calf_r")), 9.8f},
        {Bone(TEXT("calf_l")), Bone(TEXT("foot_l")), 7.8f},
        {Bone(TEXT("calf_r")), Bone(TEXT("foot_r")), 7.8f}
    }};
    const double Duration = Sequence.GetPlayLength();
    if (!FMath::IsFinite(Duration) || Duration < 0 || Duration > 1.000001)
        throw std::runtime_error("SANM animation must fit 60 samples; trim to <= 1 second");
    const int32 Frames = FMath::Clamp(static_cast<int32>(FMath::CeilToInt(Duration*60.0-1e-5)), 1, 60);
    std::vector<Baker::Pose> Result;
    TArray<FTransform> Component;
    Component.SetNum(Ref.GetNum());
    for (int32 F=0; F<Frames; ++F)
    {
        // 按 60 Hz 取样。动画里的骨骼变换通常相对父骨骼，需要沿骨架层级累积，才能在同一坐标系下比较关节位置。
        const double Time = static_cast<double>(F)/60.0;
        for (int32 I=0; I<Ref.GetNum(); ++I)
        {
            // 一段动作可能只给部分骨骼写了关键帧。先取此骨骼相对父节点的参考姿态，找到同名轨道才用当前采样时刻的动画值替换。
            FTransform Local = Ref.GetRefBonePose()[I];
            if (Tracks.Contains(Ref.GetBoneName(I)))
                Sequence.GetBoneTransform(Local, FSkeletonPoseBoneIndex(I), FAnimExtractContext(Time), true);
            const int32 Parent = Ref.GetParentIndex(I);
            Component[I] = Parent == INDEX_NONE ? Local : Local * Component[Parent];
        }
        // 再用根骨骼的逆变换去掉整个人的位移和朝向，保存相对角色根部的姿态，运行时才能把同一动作放在不同的角色位置。
        const FTransform Root = Component[0];
        Baker::Pose Pose{};
        for (std::size_t I=0; I<Pairs.size(); ++I)
        {
            const Pair& P = Pairs[I];
            const FVector A = Root.InverseTransformPosition(Component[P.A].GetLocation());
            FVector B = Root.InverseTransformPosition(Component[P.B].GetLocation());
            if (I==0) B=A+(A-B).GetSafeNormal()*11.0; // 头部胶囊向远离颈部的方向延长。
            Pose[I]={ToVec(A),ToVec(B),P.Radius};
        }
        Result.push_back(Pose);
    }
    return Result;
}
}

// Commandlet 在编辑器环境离线工作，不以游戏客户端或对局服务器方式启动；将错误输出到控制台，便于批处理查看返回码和原因。
UBfSimBakerCommandlet::UBfSimBakerCommandlet()
{
    IsClient = false;
    IsServer = false;
    IsEditor = true;
    LogToConsole = true;
}

// 从 -Map 和七个动作参数读取 UE 资产，地图和动作分别编码。返回 0 表示完成，读取、验证或写出失败会记录错误并返回 1。
int32 UBfSimBakerCommandlet::Main(const FString& Params)
{
    try
    {
        FString Map, Output;
        if (!FParse::Value(*Params, TEXT("Map="), Map) || !FParse::Value(*Params, TEXT("Out="), Output))
            throw std::runtime_error("Expected -Map=/Game/Maps/Map -Out=<dir> and seven -Anim<Name>= paths");
        FMapOptions Options = ParseMapOptions(Params);
        UWorld* World = UEditorLoadingAndSavingUtils::LoadMap(Map);
        if (!World) throw std::runtime_error("Failed to load world: " + Utf8(Map));
        const auto Scene = ExtractWorld(*World, Options);
        Baker::ActionSet Actions;
        // 七个命令行参数依固定顺序映射到动作表的下标。每项都要能加载为动画序列，缺一项就停止，避免写出动作编号错位的文件。
        const TCHAR* Keys[] = {TEXT("AnimStand="),TEXT("AnimRun="),TEXT("AnimCrouch="),
            TEXT("AnimCrouchRun="),TEXT("AnimSlide="),TEXT("AnimVault="),TEXT("AnimAir=")};
        for (int32 I=0; I<7; ++I)
        {
            FString Path;
            if (!FParse::Value(*Params, Keys[I], Path))
                throw std::runtime_error("Missing -" + Utf8(Keys[I]));
            auto* Sequence = LoadObject<UAnimSequence>(nullptr, *Path);
            if (!Sequence) throw std::runtime_error("Failed to load animation: " + Utf8(Path));
            Actions[I] = SampleSequence(*Sequence);
        }
        // 地图和动作先全部通过编码检查，再创建输出目录和文件。
        if (Options.bV2) Baker::EncodeSimMapV2(Scene, Options.Meta);
        else Baker::EncodeSimMap(Scene);
        Baker::EncodeSimAnim(Actions);
        const auto Dir = std::filesystem::path(*Output);
        std::filesystem::create_directories(Dir);
        WriteMap(Scene, Options, Dir);
        Baker::WriteSimAnim(Actions, Dir/"tactical.simanim");
        Baker::WriteSimAnim(Actions, Dir/"tactical_legacy.simanim", true);
        UE_LOG(LogTemp, Display, TEXT("BF Baker wrote SMAP, SANM and metadata to %s"), *Output);
        return 0;
    }
    catch (const std::exception& E)
    {
        UE_LOG(LogTemp, Error, TEXT("BF Baker: %s"), UTF8_TO_TCHAR(E.what()));
        return 1;
    }
}

#if WITH_DEV_AUTOMATION_TESTS
// 在临时预览世界里放置真实的关卡标记，不依赖美术关卡，也不修改编辑器正在打开的地图。
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FBfBakerMapTest, "BfBaker.MapExport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)
bool FBfBakerMapTest::RunTest(const FString& Parameters)
{
    try
    {
        FPreviewScene Preview(FPreviewScene::ConstructionValues().SetCreateDefaultLighting(false));
        UWorld* World = Preview.GetWorld();
        if (!TestNotNull(TEXT("创建预览世界"), World)) return false;
        auto* Legacy = World->SpawnActor<ATargetPoint>();
        auto* Flag = World->SpawnActor<ATargetPoint>();
        auto* Point = World->SpawnActor<ATargetPoint>(FVector(100, -200, 300), FRotator::ZeroRotator);
        if (!TestTrue(TEXT("创建关卡标记"), Legacy && Flag && Point)) return false;
        Legacy->Tags = {TEXT("BfFlag=A"), TEXT("BfRadiusCm=450"), TEXT("BfSpawn=0")};
        Flag->Tags = {TEXT("BfFlag=B:725")};
        Point->Tags = {TEXT("BfLocalSpawn=1")};

        const auto Rejects = [](const TCHAR* Args)
        {
            try { ParseMapOptions(Args); }
            catch (const std::runtime_error&) { return true; }
            return false;
        };
        TestTrue(TEXT("版本号必须完整且有效"), Rejects(TEXT("-SmapVersion=3")) && Rejects(TEXT("-SmapVersion=2.1")));
        TestTrue(TEXT("地图名称不允许跨目录"), Rejects(TEXT("-MapName=../escape")));
        auto Default = ParseMapOptions(TEXT(""));
        const auto V1 = ParseMapOptions(TEXT("-SmapVersion=1"));
        const auto V2 = ParseMapOptions(TEXT("-SmapVersion=2"));
        TestTrue(TEXT("默认使用旧版文件名与格式"), !Default.bV2 && !V1.bV2 && Default.MapName == TEXT("scene"));
        TestTrue(TEXT("新版默认主题和模式"), V2.bV2 && V2.Meta.theme_id == "rotterdam_harbor" &&
            V2.Meta.default_mode == "conquest_standard");
        auto Custom = ParseMapOptions(TEXT("-SmapVersion=2 -ThemeId=training_range -DefaultMode=conquest_blitz -MapName=depot"));
        const auto LegacyScene = ExtractWorld(*World, Default);
        TestTrue(TEXT("旧版保持原始旗点名称和默认半径"), LegacyScene.flags.size() == 2 &&
            LegacyScene.flags[1].name == "B:725" && LegacyScene.flags[1].radius == 6.f);
        const auto Scene = ExtractWorld(*World, Custom);
        TestTrue(TEXT("新旧旗点写法都保留名称，并把半径换成米"), Scene.flags.size() == 2 &&
            Scene.flags[0].name == "A" && Scene.flags[0].radius == 4.5f &&
            Scene.flags[1].name == "B" && Scene.flags[1].radius == 7.25f);
        TestTrue(TEXT("出生区和精确点分别记录队伍"), Scene.spawns.size() == 1 && Scene.spawns[0].team == 0 &&
            Custom.Meta.local_spawns.size() == 1 && Custom.Meta.local_spawns[0].team == 1);
        if (Custom.Meta.local_spawns.empty()) return false;
        const auto P = Custom.Meta.local_spawns[0].pos_sim_m;
        TestTrue(TEXT("精确点只换轴和换算一次"), P.x == -2.f && P.y == 3.f && P.z == 1.f);

        // 验证实际写出的二进制和配套文本。每次使用独立目录，避免上次的文件掩盖写入失败。
        const FString Folder = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() /
            TEXT("Verification/BfBaker") / FGuid::NewGuid().ToString());
        const std::filesystem::path Dir(*Folder);
        std::filesystem::create_directories(Dir);
        WriteMap(LegacyScene, Default, Dir);
        WriteMap(Scene, Custom, Dir);
        const auto CheckFiles = [&](const FString& Stem, const Baker::Bytes& Expected, const TCHAR* Format)
        {
            TArray<uint8> Bytes;
            FString Review;
            return FFileHelper::LoadFileToArray(Bytes, *(Folder / (Stem + TEXT(".simmap")))) &&
                static_cast<std::size_t>(Bytes.Num()) == Expected.size() &&
                FMemory::Memcmp(Bytes.GetData(), Expected.data(), Expected.size()) == 0 &&
                FFileHelper::LoadFileToString(Review, *(Folder / (Stem + TEXT(".json")))) && Review.Contains(Format);
        };
        TestTrue(TEXT("默认输出与共享 v1 编码一致"), CheckFiles(TEXT("scene"), Baker::EncodeSimMap(LegacyScene), TEXT("SMAP v1")));
        const Baker::MapV2Meta ExpectedMeta{"training_range", "conquest_blitz", {{1, {-2.f, 3.f, 1.f}}}};
        TestTrue(TEXT("自定义文件与共享 v2 编码一致"), CheckFiles(TEXT("depot"),
            Baker::EncodeSimMapV2(Scene, ExpectedMeta), TEXT("SMAP v2")));
        AddInfo(FString::Printf(TEXT("SMAP 导出目录 %s"), *Folder));
        return true;
    }
    catch (const std::exception& E)
    {
        AddError(UTF8_TO_TCHAR(E.what()));
        return false;
    }
}
#endif
