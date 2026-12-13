#include "simmap_writer.hpp"
#include "bf_format/smap_format.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <locale>
#include <map>
#include <numbers>
#include <sstream>
#include <utility>

namespace bf::baker {
namespace {
// 写入模拟地图前，任何坐标非有限或绝对值超过 100000 都会报错，避免产生超出核心取值范围的几何。
void CheckVec(Vec3 p) {
    if (!Finite(p) || std::max({std::abs(p.x),std::abs(p.y),std::abs(p.z)}) > bf_format::kSmapCoordinateLimit)
        throw std::invalid_argument("SMAP coordinate outside core limits");
}
void CheckRotation(double angle) {
    if (!std::isfinite(angle) || std::abs(angle)>360)
        throw std::invalid_argument("rot_z_deg must be finite and within [-360, 360]");
}
// 和核心一样，在模拟坐标的 XY 平面里绕盒心旋转。角点编号沿用 MakeUeBox 的 UE 轴顺序，
// 换轴后第 1、2、0 位分别决定模拟 X、Y、Z 的正负，原有三角形下标可直接沿用。
std::array<Vec3,8> RotatedCorners(const Geometry& g) {
    const double radians=g.rotation_z_degrees*(std::numbers::pi/180.0);
    const double c=std::cos(radians), s=std::sin(radians);
    const auto h=g.local_half_extent, p=g.rotation_center;
    std::array<Vec3,8> corners{};
    for (unsigned i=0;i<8;++i) {
        const float x=(i&2)?h.x:-h.x, y=(i&4)?h.y:-h.y;
        corners[i]={static_cast<float>(p.x+c*x-s*y),static_cast<float>(p.y+s*x+c*y),
                    p.z+((i&1)?h.z:-h.z)};
    }
    return corners;
}
// 盒子用中心和半尺寸就能还原，凸体则写相对于中心的顶点。先验证几何再写字节，避免无效形状进入核心。
void EncodeGeometry(Bytes& out,const Geometry& g) {
    ValidateOutwardConvex(g.mesh);
    for (auto p:g.mesh.vertices) CheckVec(p);
    CheckRotation(g.rotation_z_degrees);
    if (g.rotation_z_degrees!=0) {
        // 支撑表和审阅文件用旋转后的八个角。二进制只存原尺寸和角度，不能再用旋转后的外框代替原尺寸。
        const auto h=g.local_half_extent;
        CheckVec(g.rotation_center);
        CheckVec(h);
        if (!g.box || g.mesh.vertices.size()!=8 || std::min({h.x,h.y,h.z}) < bf_format::kSmapMinHalfExtent)
            throw std::invalid_argument("invalid rotated box");
        const auto expected=RotatedCorners(g);
        for (unsigned i=0;i<8;++i) {
            const auto d=g.mesh.vertices[i]-expected[i];
            if (d.x!=0 || d.y!=0 || d.z!=0) throw std::invalid_argument("inconsistent rotated box");
        }
        Put(out,0,1); PutVec(out,g.rotation_center); PutVec(out,h); PutFloat(out,g.rotation_z_degrees);
        return;
    }
    const Aabb b=Bounds(g.mesh.vertices);
    const Vec3 center=(b.min+b.max)*0.5f;
    CheckVec(center);
    Put(out,g.box?0:1,1); PutVec(out,center);
    if (g.box) {
        const auto half=(b.max-b.min)*0.5f;
        CheckVec(half);
        // 未旋转时保留旧版从角点求半尺寸的顺序，确保原有地图的每个字节都不变。
        if (g.mesh.vertices.size()!=8) throw std::invalid_argument("invalid box topology");
        // 八个角各有一个 0 到 7 的编号。corners 对应位置 1 代表已经见过这个角，用于排除重复角点或并非盒角的坐标。
        unsigned corners=0;
        for (auto p:g.mesh.vertices) {
            unsigned mask=0;
            const float a[]={p.x,p.y,p.z}, lo[]={b.min.x,b.min.y,b.min.z}, hi[]={b.max.x,b.max.y,b.max.z};
            for (unsigned i=0;i<3;++i) {
                if (a[i]==hi[i]) mask|=1u<<i;
                else if (a[i]!=lo[i]) throw std::invalid_argument("non-box vertex");
            }
            if (corners&(1u<<mask)) throw std::invalid_argument("duplicate box corner");
            corners|=1u<<mask;
        }
        PutVec(out,half); PutFloat(out,0.0f);
    } else {
        // 标签 1 对应 14 + 12 × 顶点数 个字节。每个顶点的三个浮点数都相对于同一中心。
        Put(out,g.mesh.vertices.size(),1);
        for (auto p:g.mesh.vertices) { CheckVec(p-center); PutVec(out,p-center); }
    }
}
// 逐层向上找。地基算第 1 层，同时被多个构件托住的部件只在第一次到达时计入。
unsigned SupportDepth(const SupportGraph& graph) {
    unsigned depth = 0;
    std::uint64_t seen = 0;
    for (auto layer = graph.foundation_mask; layer != 0; ) {
        ++depth;
        seen |= layer;
        std::uint64_t next = 0;
        // 每次取出最右侧的 1，再清掉这一位。每个构件的支撑表只需读一次。
        for (auto bits = layer; bits; bits &= bits - 1)
            next |= graph.support_mask[std::countr_zero(bits)];
        layer = next & ~seen;
    }
    return depth;
}

struct SceneAnalysis {
    MapSummary summary;
    std::vector<SupportGraph> graphs;
};

SceneAnalysis AnalyzeScene(const Scene& scene) {
    if (scene.statics.size() > bf_format::kMaxStaticGeometry || scene.buildings.size() > bf_format::kMaxBuildings)
        throw std::invalid_argument("SMAP core count limit exceeded");
    SceneAnalysis result;
    auto& stats = result.summary;
    bool first = true;
    auto include = [&](const Geometry& g) {
        const auto box = Bounds(g.mesh.vertices);
        // 从实际第一个物体开始，避免把远离原点的场景错误地扩到原点。空图保留全零。
        auto& range = stats.bounds;
        if (first) {
            range = box;
            first = false;
        } else {
            range.min = {std::min(range.min.x, box.min.x), std::min(range.min.y, box.min.y),
                         std::min(range.min.z, box.min.z)};
            range.max = {std::max(range.max.x, box.max.x), std::max(range.max.y, box.max.y),
                         std::max(range.max.z, box.max.z)};
        }
        if (!g.box) ++stats.hull_count;
        else if (g.rotation_z_degrees != 0) ++stats.rotated_box_count;
        return box;
    };
    for (const auto& g : scene.statics) include(g);
    result.graphs.reserve(scene.buildings.size());
    // 一栋最多 64 件。复用同一块临时数组，保持包围盒顺序与构件编号一致。
    std::array<Aabb, bf_format::kMaxBuildingPieces> parts;
    for (const auto& b : scene.buildings) {
        if (b.pieces.size() > parts.size()) throw std::invalid_argument("too many building pieces");
        std::transform(b.pieces.begin(), b.pieces.end(), parts.begin(), include);
        const auto& graph = result.graphs.emplace_back(SolveSupport(std::span(parts).first(b.pieces.size()), b.ground_y));
        stats.max_support_depth = std::max(stats.max_support_depth, SupportDepth(graph));
    }
    return result;
}
// 场景名字可以包含引号等字符。逐字节转义 JSON 特殊符号和控制字符，保持审阅文件可由标准 JSON 解析器读取。
void JsonString(std::ostream& o,const std::string& s) {
    o<<'"';
    for (unsigned char c:s) {
        if (c=='"'||c=='\\') o<<'\\'<<char(c);
        else if (c<32) o<<"\\u00"<<std::hex<<std::setw(2)<<std::setfill('0')<<unsigned(c)<<std::dec<<std::setfill(' ');
        else o<<char(c);
    }
    o<<'"';
}
// 将三维坐标输出为 JSON 数组 [x,y,z]，供文本元数据使用。
void Vector(std::ostream& o,Vec3 p) { o<<'['<<p.x<<','<<p.y<<','<<p.z<<']'; }
// 用带引号的固定 16 位十六进制串保存 64 位掩码或校验值，读回时不会经 JSON 浮点数丢失低位。
void Hex(std::ostream& o,std::uint64_t n) {
    o<<'"'<<std::hex<<std::setw(16)<<std::setfill('0')<<n<<std::dec<<std::setfill(' ')<<'"';
}
// 配套 JSON 保留完整顶点和三角形次序供校验器审核，二进制凸包只保存建形状所需的点。两者描述同一份几何。
void GeometryJson(std::ostream& o,const Geometry& g) {
    o<<"{\"name\":"; JsonString(o,g.name);
    if (g.rotation_z_degrees!=0) o<<",\"rotation_z_degrees\":"<<g.rotation_z_degrees;
    o<<",\"vertices_sim_m\":[";
    for (std::size_t i=0;i<g.mesh.vertices.size();++i) { if(i) o<<','; Vector(o,g.mesh.vertices[i]); }
    // 当前三角形已经翻面。把后两个下标再交换一次即可还原 UE 输入顺序，写出两组方便对照。
    o<<"],\"triangles_ue\":[";
    for (std::size_t i=0;i<g.mesh.triangles.size();++i) {
        if(i) o<<',';
        const auto& t=g.mesh.triangles[i];
        o<<'['<<t[0]<<','<<t[2]<<','<<t[1]<<']';
    }
    o<<"],\"triangles_sim\":[";
    for (std::size_t i=0;i<g.mesh.triangles.size();++i) {
        if(i) o<<',';
        const auto& t=g.mesh.triangles[i];
        o<<'['<<t[0]<<','<<t[1]<<','<<t[2]<<']';
    }
    o<<"]}";
}
// 从 .scene 当前行取连续三个有限数作为 XYZ。缺少分量或值非法时抛错，外层会补上源文件行号。
Vec3 ReadVec(std::istream& in) {
    Vec3 p; if (!(in>>p.x>>p.y>>p.z)||!Finite(p)) throw std::invalid_argument("expected finite XYZ");
    return p;
}
} // namespace
// 由 UE 厘米表示的中心与半尺寸构造盒网格，再转模拟坐标；保留盒体标记让编码器选择紧凑布局。
Geometry BakeBox(std::string name,Vec3 c,Vec3 h,float rotation) {
    CheckRotation(rotation);
    Geometry g{std::move(name),BakeUeMesh(MakeUeBox(c,h)),true};
    if (rotation!=0) {
        g.rotation_z_degrees=rotation;
        g.rotation_center=UeToSim(c);
        g.local_half_extent=UeToSim(h);
        const auto corners=RotatedCorners(g);
        g.mesh.vertices.assign(corners.begin(),corners.end());
        ValidateOutwardConvex(g.mesh);
    }
    return g;
}
// 将输入网格烘焙为模拟坐标的凸形，标为非盒体，写出时保留顶点形状。
Geometry BakeHull(std::string name,const Mesh& source) {
    return {std::move(name),BakeUeMesh(source),false};
}
namespace {
// dir 是沿着哪条 UE 轴上坡。先选上坡方向，再选垂直于它的横向，保证四种方向的面都按同一种顺序连接。
Mesh MakeUeWedge(Vec3 c,Vec3 h,const std::string& dir) {
    Vec3 up,side;
    if (dir=="+x")      { up={ h.x,0,0}; side={0, h.y,0}; }
    else if (dir=="-x") { up={-h.x,0,0}; side={0,-h.y,0}; }
    else if (dir=="+y") { up={0, h.y,0}; side={-h.x,0,0}; }
    else if (dir=="-y") { up={0,-h.y,0}; side={ h.x,0,0}; }
    else throw std::invalid_argument("wedge direction must be +x, -x, +y or -y");
    // 0、2 在坡脚，1、3 在高端下方，4、5 就在 1、3 正上方。底面、竖直端面和斜面各用两个三角形。
    const Vec3 height{0,0,h.z};
    Mesh m;
    m.vertices={c-up-side-height,c+up-side-height,c-up+side-height,c+up+side-height,
                c+up-side+height,c+up+side+height};
    m.triangles={{0,1,3},{0,3,2},{1,4,5},{1,5,3},{0,4,1},{2,3,5},{0,2,5},{0,5,4}};
    return m;
}

// 模板里保留厘米坐标。每次放置都先加偏移、再换轴和单位，结果和手写最终坐标一致。
struct Shape {
    std::string name,dir;
    Vec3 center,half;
    bool hull{};
    float rotation{};

    Geometry Bake(const std::string& prefix,Vec3 offset) const {
        const auto c=center+offset;
        if (!dir.empty()) return BakeHull(prefix+name,MakeUeWedge(c,half,dir));
        if (hull) return BakeHull(prefix+name,MakeUeBox(c,half));
        return BakeBox(prefix+name,c,half,rotation);
    }
};

Shape ReadShape(std::istream& in,const std::string& cmd) {
    Shape shape;
    if (!(in>>shape.name)) throw std::invalid_argument("missing geometry name");
    shape.center=ReadVec(in);
    shape.half=ReadVec(in);
    if (std::min({shape.half.x,shape.half.y,shape.half.z})<=0)
        throw std::invalid_argument("geometry needs positive half extents");
    shape.hull=cmd=="hullbox" || cmd=="hullpiece";
    if (cmd=="wedge") {
        if (!(in>>shape.dir)) throw std::invalid_argument("missing wedge direction");
    } else if (!shape.hull && (in>>std::ws) && !in.eof()) {
        // 只要还有内容，就必须读到一个合法角度。拼错的文本不能悄悄当成默认值 0。
        double angle;
        if (!(in>>angle)) throw std::invalid_argument("invalid rot_z_deg");
        CheckRotation(angle);
        shape.rotation=static_cast<float>(angle);
    }
    return shape;
}

struct BuildingTemplate {
    std::string name;
    float ground_cm{};
    std::vector<Shape> pieces;
};
struct SceneTemplate {
    // 两种用法互斥。整组静态物体和楼放在场景里，独立构件组则放进当前楼里。
    std::vector<Shape> statics;
    std::vector<BuildingTemplate> buildings;
    std::vector<Shape> pieces;
};

void Place(const SceneTemplate& source,const std::string& prefix,Vec3 offset,Scene& scene,Building* current) {
    if (current) {
        if (source.pieces.empty()) throw std::invalid_argument("expected piece template inside building");
        if (current->pieces.size() + source.pieces.size() > bf_format::kMaxBuildingPieces)
            throw std::invalid_argument("too many building pieces");
        for (const auto& item:source.pieces) current->pieces.push_back(item.Bake(prefix,offset));
        return;
    }
    if (!source.pieces.empty()) throw std::invalid_argument("piece template requires a building");
    if (scene.statics.size() + source.statics.size() > bf_format::kMaxStaticGeometry ||
        scene.buildings.size() + source.buildings.size() > bf_format::kMaxBuildings)
        throw std::invalid_argument("placed template exceeds SMAP limits");
    for (const auto& item:source.statics) scene.statics.push_back(item.Bake(prefix,offset));
    for (const auto& b:source.buildings) {
        // 整栋楼上移时，地面高度也要跟着上移，否则原来接地的柱子会被判成悬空。
        Building copy{prefix+b.name,(b.ground_cm+offset.z)*0.01f,{}};
        for (const auto& item:b.pieces) copy.pieces.push_back(item.Bake(prefix,offset));
        scene.buildings.push_back(std::move(copy));
    }
}
} // namespace

// 按行解释 .scene。模板先记录形状，只有 place 才会在地图里生成物体。楼和模板各自用一个 end 结束。
Scene LoadScene(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot open "+path.string());
    Scene s; Building* current=nullptr;
    std::map<std::string,SceneTemplate> templates;
    SceneTemplate* defining=nullptr;
    BuildingTemplate* templateBuilding=nullptr;
    // 每一行都重置解析状态，# 后的文本跳过。错误会附上源文件的行号，便于回到场景描述定位问题。
    std::string line; unsigned n=0;
    while (std::getline(file,line)) {
        ++n;
        std::istringstream in(line.substr(0,line.find('#'))); in.imbue(std::locale::classic());
        std::string cmd,name,extra;
        if (!(in>>cmd)) continue;
        try {
            if (cmd=="template") {
                if (current || defining || !(in>>name)) throw std::invalid_argument("invalid or nested template");
                auto [it,inserted]=templates.try_emplace(name);
                if (!inserted) throw std::invalid_argument("duplicate template "+name);
                defining=&it->second;
            } else if (cmd=="place") {
                std::string prefix;
                if (defining || !(in>>name>>prefix)) throw std::invalid_argument("invalid or nested place");
                auto it=templates.find(name);
                if (it==templates.end()) throw std::invalid_argument("unknown template "+name);
                Place(it->second,prefix,ReadVec(in),s,current);
            } else if (cmd=="end") {
                if (current) current=nullptr;
                else if (templateBuilding) {
                    if (templateBuilding->pieces.empty()) throw std::invalid_argument("empty template building");
                    templateBuilding=nullptr;
                } else if (defining) {
                    const bool global=!defining->statics.empty() || !defining->buildings.empty();
                    if (global && !defining->pieces.empty()) throw std::invalid_argument("mixed template scopes");
                    if (!global && defining->pieces.empty()) throw std::invalid_argument("empty template");
                    defining=nullptr;
                } else throw std::invalid_argument("end without building or template");
            } else if (cmd=="box"||cmd=="piece"||cmd=="hullbox"||cmd=="hullpiece"||cmd=="wedge") {
                auto shape=ReadShape(in,cmd);
                const bool piece=cmd=="piece"||cmd=="hullpiece";
                if (defining) {
                    if (templateBuilding && !piece) throw std::invalid_argument("expected piece inside building");
                    // 定义好却没放置的模板也要检查，避免拼错斜坡方向等问题留到下次才发现。
                    shape.Bake("",{});
                    auto& list=templateBuilding ? templateBuilding->pieces : (piece ? defining->pieces : defining->statics);
                    list.push_back(std::move(shape));
                } else {
                    if (piece!=bool(current)) throw std::invalid_argument("geometry in wrong scope");
                    auto& list=current ? current->pieces : s.statics;
                    list.push_back(shape.Bake("",{}));
                }
            } else if (cmd=="building") {
                float ground;
                if(current||templateBuilding||!(in>>name>>ground)||!std::isfinite(ground))
                    throw std::invalid_argument("invalid building");
                if (defining) {
                    defining->buildings.push_back({name,ground,{}});
                    templateBuilding=&defining->buildings.back();
                } else {
                    s.buildings.push_back({name,ground*0.01f,{}});
                    current=&s.buildings.back();
                }
            } else if (cmd=="flag") {
                if(current||defining||!(in>>name)) throw std::invalid_argument("invalid flag");
                auto c=ReadVec(in); float r;
                if(!(in>>r)||!std::isfinite(r)||r<=0) throw std::invalid_argument("invalid radius");
                s.flags.push_back({name,UeToSim(c),r*0.01f});
            } else if (cmd=="spawn") {
                unsigned team;
                if(current||defining||!(in>>team)||team>1) throw std::invalid_argument("invalid spawn team");
                auto c=ReadVec(in),h=ReadVec(in);
                if(std::min({h.x,h.y,h.z})<=0) throw std::invalid_argument("invalid spawn extents");
                s.spawns.push_back({team,UeToSim(c),UeToSim(h)});
            } else throw std::invalid_argument("unknown scene directive "+cmd);
            if(in>>extra) throw std::invalid_argument("unexpected trailing token");
        } catch(const std::exception& e) { throw std::runtime_error(path.string()+":"+std::to_string(n)+": "+e.what()); }
    }
    if(current||defining||file.bad()) throw std::runtime_error(path.string()+": unterminated building/template or read failure");
    return s;
}
namespace {
// 这段数据就是 v1 的全部负载。v2 复用完全相同的几何和支撑表，然后继续追加数据，所以暂时不加文件头。
Bytes GeometryPayload(const Scene& scene,const SceneAnalysis& analysis) {
    Bytes payload;
    // 先按盒体的大小预留空间。凸包比盒体大，遇到它时仍可自动扩容。
    std::size_t size = 4 + 29 * scene.statics.size();
    for (const auto& b : scene.buildings) size += 521 + 29 * b.pieces.size();
    payload.reserve(size);
    Put(payload,scene.statics.size(),2); Put(payload,scene.buildings.size(),2);
    for(const auto& g:scene.statics) EncodeGeometry(payload,g);
    for(std::size_t i=0;i<scene.buildings.size();++i) {
        const auto& b=scene.buildings[i];
        const auto& graph=analysis.graphs[i];
        // 从本栋记录起点算，偏移 0 是件数，1..8 是地基，9..520 是 64 行邻接表。
        // 每行 8 字节，行 i 的位 j 代表 i 托住 j。哪怕只有三件，也要写完空行才能写第一个几何体。
        Put(payload,b.pieces.size(),1);
        Put(payload,graph.foundation_mask,8);
        for(auto mask:graph.support_mask) Put(payload,mask,8);
        for(const auto& g:b.pieces) EncodeGeometry(payload,g);
    }
    return payload;
}

// v1 只在审阅文件中记录旗点和出生区，v2 还要把它们写进二进制。两处采用相同的坐标和尺寸检查。
void CheckFlag(const Flag& flag) {
    CheckVec(flag.center);
    if (!std::isfinite(flag.radius) || flag.radius <= 0)
        throw std::invalid_argument("bad flag radius");
}
void CheckSpawn(const Spawn& spawn) {
    CheckVec(spawn.center);
    CheckVec(spawn.half_extent);
    const auto h = spawn.half_extent;
    if (spawn.team > 1 || std::min({h.x, h.y, h.z}) <= 0)
        throw std::invalid_argument("bad spawn");
}

// 尾块中的名称长度和列表行数各占一个字节。先检查上限，避免过大的数字被截短，导致读后续字段时错位。
void CheckV2(const Scene& scene,const MapV2Meta& meta) {
    if (meta.theme_id.empty() || meta.theme_id.size() > bf_format::kMaxIdLen ||
        meta.theme_id.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
        throw std::invalid_argument("SMAP v2 theme_id must match [a-z0-9_-]{1,64}");
    if (meta.default_mode.empty() || meta.default_mode.size() > bf_format::kMaxIdLen ||
        std::any_of(meta.default_mode.begin(), meta.default_mode.end(),
                    [](unsigned char c) { return c < 32 || c > 126; }))
        throw std::invalid_argument("SMAP v2 default_mode needs 1..64 printable ASCII bytes");
    if (scene.flags.size() > bf_format::kMaxFlags || scene.spawns.size() > bf_format::kMaxSpawnZones ||
        meta.local_spawns.size() > bf_format::kMaxSpawnPoints)
        throw std::invalid_argument("SMAP v2 exceeds 8 flags, 16 spawn zones or 64 local spawns");
    for (const auto& flag : scene.flags) {
        if (flag.name.empty() || flag.name.size() > bf_format::kMaxNameLen)
            throw std::invalid_argument("SMAP v2 flag name needs 1..16 bytes");
        CheckFlag(flag);
    }
    for (const auto& zone : scene.spawns) CheckSpawn(zone);
    for (const auto& point : meta.local_spawns) {
        if (point.team > 1) throw std::invalid_argument("SMAP v2 local spawn team must be 0 or 1");
        CheckVec(point.pos_sim_m);
    }
}

// 长度按 UTF-8 字节数计算。字符串后面没有额外的结束符，紧接着就是下一个字段。
void PutMapString(Bytes& out,const std::string& text) {
    Put(out, text.size(), 1);
    out.insert(out.end(), text.begin(), text.end());
}

// 两版审阅文件共用几何、旗点和出生区的输出格式。传入空指针时保持 v1 的字段和排版。
std::string MapMetadata(const Scene& scene,const MapV2Meta* meta,std::uint64_t crc,
                        const SceneAnalysis& analysis,bool minify=false) {
    std::ostringstream o;
    o.imbue(std::locale::classic()); o<<std::setprecision(9);
    // 只在写分隔符时选择是否换行，不能直接删掉名字或说明中的空白字符。
    const char* nl = minify ? "" : "\n";
    o<<'{'<<nl<<"\"format\":\"SMAP v"<<(meta ? bf_format::kSmapVersionV2 : bf_format::kSmapVersionV1)
     <<"\",\"coordinates\":\"RH-YUp-m\",\"source_coordinates\":\"LH-ZUp-cm\",\"crc64\":";
    Hex(o,crc);
    if (meta) {
        o<<','<<nl<<"\"theme_id\":"; JsonString(o,meta->theme_id);
        o<<','<<nl<<"\"default_mode\":"; JsonString(o,meta->default_mode);
        const auto& stats = analysis.summary;
        o<<','<<nl<<"\"summary\":{\"bounds_min_m\":"; Vector(o,stats.bounds.min);
        o<<",\"bounds_max_m\":"; Vector(o,stats.bounds.max);
        o<<",\"max_support_depth\":"<<stats.max_support_depth
         <<",\"rotated_box_count\":"<<stats.rotated_box_count<<",\"hull_count\":"<<stats.hull_count<<'}';
        o<<','<<nl<<"\"local_spawns\":[";
        for (std::size_t i = 0; i < meta->local_spawns.size(); ++i) {
            const auto& point = meta->local_spawns[i];
            if (i) o<<',';
            o<<"{\"team\":"<<point.team<<",\"pos_sim_m\":";
            Vector(o,point.pos_sim_m);
            o<<'}';
        }
        o<<']';
    }
    o<<','<<nl<<"\"flags\":[";
    for(std::size_t i=0;i<scene.flags.size();++i) {
        const auto& f=scene.flags[i];
        if (!meta) CheckFlag(f); // v2 已在 CheckV2 中检查过。
        if(i) o<<',';
        o<<"{\"name\":"; JsonString(o,f.name);
        o<<",\"center_sim_m\":"; Vector(o,f.center); o<<",\"center_ue_cm\":"; Vector(o,SimToUe(f.center));
        o<<",\"radius_m\":"<<f.radius<<'}';
    }
    o<<"],"<<nl<<"\"spawns\":[";
    for(std::size_t i=0;i<scene.spawns.size();++i) {
        const auto& s=scene.spawns[i];
        if (!meta) CheckSpawn(s);
        if(i) o<<',';
        o<<"{\"team\":"<<s.team<<",\"center_sim_m\":"; Vector(o,s.center);
        o<<",\"center_ue_cm\":"; Vector(o,SimToUe(s.center)); o<<",\"half_extent_sim_m\":"; Vector(o,s.half_extent); o<<'}';
    }
    o<<"],"<<nl<<"\"static_geometry\":["<<nl;
    for(std::size_t i=0;i<scene.statics.size();++i) { if(i) o<<','<<nl; GeometryJson(o,scene.statics[i]); }
    o<<"],"<<nl<<"\"buildings\":["<<nl;
    for(std::size_t i=0;i<scene.buildings.size();++i) {
        const auto& b=scene.buildings[i];
        const auto& graph=analysis.graphs[i];
        if(i) o<<','<<nl;
        o<<"{\"name\":"; JsonString(o,b.name); o<<",\"ground_y_m\":"<<b.ground_y<<",\"alive_mask\":";
        Hex(o,graph.alive_mask); o<<",\"foundation_mask\":"; Hex(o,graph.foundation_mask);
        o<<",\"pieces\":["<<nl;
        for(std::size_t j=0;j<b.pieces.size();++j) { if(j) o<<','<<nl; GeometryJson(o,b.pieces[j]); }
        o<<"]}";
    }
    o<<']'<<nl<<'}'<<nl;
    return std::move(o).str();
}

// 先在内存中完成两份内容的检查和编码，再打开目标文件，避免输入有误时清空已有成品。
void WriteMapFiles(const std::filesystem::path& file,const Bytes& bytes,
                   const std::filesystem::path& metadata,const std::string& json) {
    std::ofstream m(metadata,std::ios::binary|std::ios::trunc);
    m<<json; m.close();
    if(!m) throw std::runtime_error("cannot write metadata "+metadata.string());
    WriteBinary(file,bytes);
}
} // namespace

// 保留原有入口。v1 的二进制负载只包含几何和支撑关系，战术标记只随 JSON 输出。
Bytes EncodeSimMap(const Scene& scene) {
    return Wrap(bf_format::kSmapMagic, 0, GeometryPayload(scene,AnalyzeScene(scene)), bf_format::kSmapVersionV1);
}
void WriteSimMap(const Scene& scene,const std::filesystem::path& file,const std::filesystem::path& metadata) {
    const auto analysis = AnalyzeScene(scene);
    const auto bytes = Wrap(bf_format::kSmapMagic, 0, GeometryPayload(scene,analysis), bf_format::kSmapVersionV1);
    WriteMapFiles(file,bytes,metadata,MapMetadata(scene,nullptr,bf_format::ReadLittle(bytes,8,8),analysis));
}

namespace {
Bytes EncodeV2(const Scene& scene,const MapV2Meta& meta,const SceneAnalysis& analysis) {
    auto payload = GeometryPayload(scene,analysis);
    PutMapString(payload,meta.theme_id);
    PutMapString(payload,meta.default_mode);

    // 三张表都先写行数，再按原顺序逐行写入。空表也要写一个 0。
    Put(payload,scene.flags.size(),1);
    for (const auto& flag : scene.flags) {
        PutMapString(payload,flag.name);
        PutVec(payload,flag.center);
        PutFloat(payload,flag.radius);
    }
    Put(payload,scene.spawns.size(),1);
    for (const auto& zone : scene.spawns) {
        Put(payload,zone.team,1);
        PutVec(payload,zone.center);
        PutVec(payload,zone.half_extent);
    }
    Put(payload,meta.local_spawns.size(),1);
    for (const auto& point : meta.local_spawns) {
        Put(payload,point.team,1);
        PutVec(payload,point.pos_sim_m);
    }
    // 最后统一加上版本 2 的文件头，CRC64 因而同时覆盖几何和战术信息。
    return Wrap(bf_format::kSmapMagic, 0, payload, bf_format::kSmapVersionV2);
}
} // namespace

Bytes EncodeSimMapV2(const Scene& scene,const MapV2Meta& meta) {
    CheckV2(scene,meta);
    return EncodeV2(scene,meta,AnalyzeScene(scene));
}

std::string SimMapV2Metadata(const Scene& scene,const MapV2Meta& meta,std::uint64_t crc) {
    CheckV2(scene,meta);
    return MapMetadata(scene,&meta,crc,AnalyzeScene(scene));
}

BakedMapV2 BakeSimMapV2(const Scene& scene,const MapV2Meta& meta,bool minify) {
    CheckV2(scene,meta);
    const auto analysis = AnalyzeScene(scene);
    auto bytes = EncodeV2(scene,meta,analysis);
    // 文件头第 8 至 15 字节已有完整校验值，无需为审阅文件再扫一遍地图。
    const auto crc = bf_format::ReadLittle(bytes,8,8);
    return {std::move(bytes), MapMetadata(scene,&meta,crc,analysis,minify), analysis.summary};
}

void WriteSimMapV2(const Scene& scene,const MapV2Meta& meta,
                   const std::filesystem::path& file,const std::filesystem::path& metadata) {
    const auto baked = BakeSimMapV2(scene,meta);
    WriteMapFiles(file,baked.bytes,metadata,baked.metadata);
}
} // namespace bf::baker
