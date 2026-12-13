#pragma once
#include "binary_writer.hpp"
#include "building_support_solver.hpp"
#include <string>

namespace bf::baker {
// 这里的 mesh 已经转换到物理核心坐标。box 决定压缩方式：规则盒子由中心和半尺寸描述，凸包还需保存局部顶点。
struct Geometry {
    std::string name;
    Mesh mesh; // 世界坐标，Y 向上，单位为米。保留朝外的三角形，便于导出 JSON 后核对。
    bool box=false;
    // 倾斜后，包住整个盒子的外框会变大。另存原来的中心和半尺寸，供核心按角度还原盒子。
    float rotation_z_degrees{};
    Vec3 rotation_center{}, local_half_extent{};
};
// 源数据遵循 UE 厘米坐标；半尺寸是中心到面的距离。返回值拥有转换后的网格和名称。
// 角度沿用地图文件的约定，绕模拟坐标的 Z 轴转动，省略时保持原方向。
Geometry BakeBox(std::string name,Vec3 center_cm,Vec3 half_extent_cm,float rotation_z_degrees=0);
// 凸包输入也要提供封闭面供检验。通过后 SMAP 只保存相对中心的顶点，核心自行构造凸包。
Geometry BakeHull(std::string name,const Mesh& source);
// pieces 的数组下标就是邻接表的行号和位号。每栋楼都从 0 编号，ground_y 已从 UE 的地面 Z 换成米。
struct Building { std::string name; float ground_y{}; std::vector<Geometry> pieces; };
// 旗点以中心和半径表示，占领区与出生区的尺寸均为米，team 取 0 或 1。
struct Flag { std::string name; Vec3 center; float radius{}; };
struct Spawn { unsigned team; Vec3 center,half_extent; };
// 静态物体全程参与碰撞。可破坏建筑分成可独立消失的部件。旗点和出生区也在这个中间对象里，导出时写进配套 JSON。
struct Scene {
    std::vector<Geometry> statics;
    std::vector<Building> buildings;
    std::vector<Flag> flags;
    std::vector<Spawn> spawns;
};
// 命令行入口逐行读 .scene，完成换轴和单位转换。UE 插件直接组装 Scene，两个入口共用下面的写入函数。
Scene LoadScene(const std::filesystem::path& path);
// 返回含头部的 SMAP。负载依次为两项数量、静态几何、各栋建筑的支撑表及其构件几何。
Bytes EncodeSimMap(const Scene& scene);
// file 是核心读取的二进制，metadata 是同名 JSON。JSON 中的 crc64 用于核对它配套的是哪份地图。
void WriteSimMap(const Scene& scene,const std::filesystem::path& file,
                 const std::filesystem::path& metadata);

// 出生区描述一个范围，精确出生点只描述一个位置。这里坐标已是模拟用的米，不能再换轴或除以 100。
struct LocalSpawn {
    unsigned team{};
    Vec3 pos_sim_m;
};
// 旗点和出生区沿用 Scene 的内容。下面三项从 map.json 读取，只在 v2 中使用。
struct MapV2Meta {
    std::string theme_id;
    std::string default_mode;
    std::vector<LocalSpawn> local_spawns;
};
// 统计量只供审阅和命令行显示。包围盒按世界坐标计算，包含固定物体和所有建筑构件。
struct MapSummary {
    Aabb bounds{};
    unsigned max_support_depth{}, rotated_box_count{}, hull_count{};
};
// 批量烘焙时一次生成两份文件，二进制和审阅文本共用同一套支撑表。
struct BakedMapV2 {
    Bytes bytes;
    std::string metadata;
    MapSummary summary;
};
BakedMapV2 BakeSimMapV2(const Scene& scene,const MapV2Meta& meta,bool minify=false);
// v2 在原有几何数据后追加战术信息，整份负载共用一个 CRC64。
Bytes EncodeSimMapV2(const Scene& scene,const MapV2Meta& meta);
// 批量烘焙时可先在内存中生成审阅文本。crc 是跳过 v2 文件头的 16 个字节后，对剩余数据算出的校验值。
std::string SimMapV2Metadata(const Scene& scene,const MapV2Meta& meta,std::uint64_t crc);
// 单张地图也可以直接写文件，分别传入 .simmap 和 .json 路径。
void WriteSimMapV2(const Scene& scene,const MapV2Meta& meta,
                   const std::filesystem::path& file,const std::filesystem::path& metadata);
} // namespace bf::baker
