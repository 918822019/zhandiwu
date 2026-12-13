#include "simanim_writer.hpp"
#include <cmath>

namespace bf::baker {
// 胶囊两端的位置需要换轴并由厘米转为米。半径是一个长度，独立缩放即可。返回新姿态，输入的 UE 采样数据保留。
Pose BakePose(const Pose& source) {
    Pose result{};
    for(std::size_t i=0;i<source.size();++i)
        result[i]={UeToSim(source[i].a),UeToSim(source[i].b),source[i].radius*0.01f};
    return result;
}
namespace {
// 用帧号对周期取余，生成往返的三角波。示例姿态用这个无单位数值缩放四肢摆动幅度。
float Stride(unsigned frame,unsigned period) {
    const auto p=frame%period, half=period/2;
    return 2.0f*static_cast<float>(p<half?p:period-p)/static_cast<float>(half)-1.0f;
}
// 生成命令行烘焙器的示例姿势。所有点用相对角色根部的 UE 厘米坐标表示，写出前再转换为核心坐标。
Pose SourcePose(Action action,unsigned frame) {
    const bool crouch=action==Action::Crouch||action==Action::CrouchRun;
    const bool slide=action==Action::Slide, vault=action==Action::Vault, air=action==Action::Air;
    const float stride=action==Action::Run?16*Stride(frame,24):action==Action::CrouchRun?10*Stride(frame,36):0;
    const float motion=slide?Stride(frame,24):vault?Stride(frame,18):0;
    const float hip=slide?33.0f:vault?72.0f:crouch?53.0f:90.0f;
    const float shoulders=slide?67.0f:vault?106.0f:crouch?88.0f:139.0f;
    const float head=slide?76.0f:vault?119.0f:crouch?102.0f:159.0f;
    const float lean=slide?20:vault?15:crouch?12:stride*stride/100.0f;
    Pose p{};
    p[0]={{lean,0,head},{lean,0,head+11},12.5f};
    p[1]={{0,0,hip},{lean,0,shoulders},18.5f};
    for(unsigned side=0;side<2;++side) {
        const float s=side?1.0f:-1.0f, swing=stride*s;
        Vec3 shoulder{lean,22*s,shoulders};
        Vec3 elbow{lean-swing+(vault?13:0),29*s,shoulders-(air||vault?13:22)};
        Vec3 hand{elbow.x+10,30*s,elbow.z-(vault?7:17)};
        Vec3 thigh{0,11.5f*s,hip};
        Vec3 knee{(slide?28:vault?34:crouch?22:air?17:2)+swing,13*s,
                  slide?19:vault?48+4*motion:crouch?30:air?57:49};
        Vec3 ankle{(slide?49+2*motion:vault?8:air?-15:0)+swing,13.5f*s,
                   slide?9:vault?32+4*motion:air?24:9};
        p[2+side]={shoulder,elbow,7.6f};
        p[4+side]={elbow,hand,6.5f};
        p[6+side]={thigh,knee,9.8f};
        p[8+side]={knee,ankle,7.8f};
    }
    return p;
}
// 粗筛圆柱必须罩住整根胶囊。半径越大，中心线两端允许的水平和垂直范围越小；长度近零的骨段也会被拒绝。
void ValidateCapsule(const Capsule& c,float height) {
    if(!std::isfinite(c.radius)||c.radius<=0||c.radius>0.65f)
        throw std::invalid_argument("invalid SANM radius");
    for(auto v:{c.a,c.b})
        if(!Finite(v)||v.y<c.radius||v.y>height-c.radius||
           v.x*v.x+v.z*v.z>(0.65f-c.radius)*(0.65f-c.radius))
            throw std::invalid_argument("SANM capsule outside core cylinder");
    const Vec3 d=c.b-c.a;
    if(Dot(d,d)<1e-6f) throw std::invalid_argument("degenerate SANM bone segment");
}
} // namespace
// 内置示例按每秒 60 个样本生成动作片段。静止姿态一帧就能循环，跑动、滑行等动作用多帧表达随时间变化的骨骼形状。
ActionSet MakeTacticalSource() {
    ActionSet set;
    constexpr std::array<unsigned,7> counts{1,24,1,36,24,18,1};
    for(unsigned a=0;a<counts.size();++a)
        for(unsigned f=0;f<counts[a];++f) set[a].push_back(SourcePose(static_cast<Action>(a),f));
    return set;
}
// 共同的编码流程只接收一份动作顺序表。文件中没有单独的动作名或总数，读写两端必须约定顺序。
Bytes EncodeSimAnim(const ActionSet& source,bool legacy_five) {
    constexpr std::array<unsigned,7> full{0,1,2,3,4,5,6};
    // 旧格式保留站立、跑、蹲、蹲跑和空中五种动作。这里按旧顺序选动作，简单截取前五项会把最后一项误写成滑铲。
    constexpr std::array<unsigned,5> legacy{0,1,2,3,6};
    // 一段动作的帧数只写一次，后面紧跟每帧的十根胶囊。先完成全部动作，最后交给 Wrap 加头。
    auto encode=[&](const auto& order) {
        Bytes payload;
        for(auto a:order) {
            const auto& frames=source[a];
            if(frames.empty()||frames.size()>60) throw std::invalid_argument("SANM frame count outside 1..60");
            Put(payload,frames.size(),2);
            // 蹲、蹲跑、滑铲使用较矮的包围圆柱。这里 a 使用源动作编号，旧包的 Air 仍然是 6。
            const float height=(a==2||a==3||a==4)?1.35f:1.95f;
            for(const auto& source_pose:frames) {
                const auto pose=BakePose(source_pose);
                for(const auto& c:pose) {
                    // 按动作允许的身体高度检查每个胶囊，再依次写端点、半径。服务器可以按动作和帧号找到当时的碰撞形状。
                    ValidateCapsule(c,height);
                    PutVec(payload,c.a);
                    PutVec(payload,c.b);
                    PutFloat(payload,c.radius);
                }
            }
        }
        return Wrap("SANM",60,payload);
    };
    return legacy_five?encode(legacy):encode(full);
}
// 根据 legacy_five 选择兼容五种动作或保存整套动作，编码成功后才把 SANM 字节写入指定文件。
void WriteSimAnim(const ActionSet& source,const std::filesystem::path& file,bool legacy_five) {
    WriteBinary(file,EncodeSimAnim(source,legacy_five));
}
} // namespace bf::baker
