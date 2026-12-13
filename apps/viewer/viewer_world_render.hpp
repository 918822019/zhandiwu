#pragma once

// 这些数据只服务于画面和声音，不写回物理世界。切换地图时随本局的反馈一起清空。
#include "bf_format/smap_format.hpp"
#include "sim_ffi.h"
#include <raylib.h>

#include <array>
#include <memory>

namespace viewer {

struct Viewer;
struct MatchFrame;
struct SceneGeometry;

struct SmokeCloud {
    Vector3 center{};
    float seconds = 0; // 剩余秒数，零表示这一个位置可供下次使用。
    static constexpr float lifetime = 8.f;
};

// 只存特效的位置和寿命，不保留核心借给本帧的指针。满了就覆盖最早的特效。
struct Particle {
    Vector3 origin{}, velocity{};
    Color color{};
    float radius{}, gravity{}, lifetime{}, age{};
};

struct ViewerFeedback {
    SimBallisticFx last_hit{};
    std::array<Particle, 384> particles{};
    std::size_t next_particle = 0;
    std::array<SmokeCloud, 16> smoke{};
    // 相机、瞄具和绘图共用同一批面片。第一次查询时才生成，地图更换时连同特效一起释放。
    mutable std::shared_ptr<const SceneGeometry> scene;
    // 每栋建筑各有一行。楼号和构件号都必须匹配，才能让碎块从正确的墙面飞出。
    std::array<std::array<float, bf_format::kMaxBuildingPieces>, bf_format::kMaxBuildings> fragment_seconds{};
    static constexpr float fragment_lifetime = 1.15f;
    unsigned last_collapse_count = 0;
    int previous_slot = -1;
    bool reloading = false;
    float stride = 0;
    Vector3 previous_feet{};
};

// 只记录镜头本身。部署结束后沿用总览的最后一帧，平滑转向本次实际出生的位置。
struct CameraMotion {
    Camera3D last_deploy{};
    bool deploying = false;
    float dive_left = 0;
    float ads = 0, zoom = 1;
    static constexpr float dive_time = .35f;
};

void EmitParticles(ViewerFeedback& feedback, const SimFxEvent& event, bool local_ads);
void AddSmoke(ViewerFeedback& feedback, Vector3 position);
void UpdateParticles(ViewerFeedback& feedback, float dt);
float SceneDistance(const Viewer& v, const SimRenderView& view, Ray ray, float limit);
Camera3D DrawWorld(Viewer& v, const MatchFrame& frame, bool ads);

} // namespace viewer
