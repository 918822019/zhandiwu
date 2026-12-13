#pragma once
#include "binary_writer.hpp"

namespace bf::baker {
// 这里按七动作文件的存储顺序编号。核心另有 AnimId，为了兼容旧包，Air 在核心的编号仍是 4。
enum class Action : std::uint8_t { Stand,Run,Crouch,CrouchRun,Slide,Vault,Air,Count };
// 命中判定把身体分成简化的胶囊体。a、b 是中心线两端，radius 是半径。一帧姿势由十个胶囊组成，无需加载角色外观。
struct Capsule { Vec3 a,b; float radius; };
// 先头和躯干，再依次为上臂、前臂、大腿、小腿，每对都先左后右。
using Pose=std::array<Capsule,10>;
// 外层按动作编号排列，内层 vector 按时间保存姿态。各动作可以有不同帧数，写入时要求在 1 至 60 帧范围内。
using ActionSet=std::array<std::vector<Pose>,7>;
// 一帧姿势以角色根部为原点。端点从 UE 厘米换为 Y 向上的米，半径仅除以 100。
Pose BakePose(const Pose& source);
// 命令行版本在内存中按 60 Hz 生成示例动作。UE 插件则从真实动画采样，两者都先得到厘米坐标。
ActionSet MakeTacticalSource();
// 传入尚未换算的动作表，内部会调用 BakePose。每段先写两字节帧数，每帧 10 × 7 × 4 = 280 字节。
// 默认写七段。legacy_five 为真时选择 0、1、2、3、6 段，保留最后的空中姿势。
Bytes EncodeSimAnim(const ActionSet& source,bool legacy_five=false);
// 每个版本分别计算自己的负载 CRC64，写入完整的 SANM 文件。
void WriteSimAnim(const ActionSet& source,const std::filesystem::path& file,bool legacy_five=false);
} // namespace bf::baker
