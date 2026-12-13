#include "simmap_writer.hpp"
#include "simanim_writer.hpp"
#include "mini_json.hpp"
#include "bf_format/smap_format.hpp"
#include <algorithm>
#include <cmath>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string_view>

using namespace bf::baker;
namespace {
// 测试条件未满足就抛出带用例说明的异常，交给入口统一报告。
void Check(bool ok,std::string_view message) {
    if(!ok) throw std::runtime_error(std::string(message));
}
// 用于应该被拒绝的输入。回调抛出标准异常即通过，若顺利返回则说明错误资产被接受。
template<class F> void Reject(F f,std::string_view message) {
    try { f(); } catch(const std::exception&) { return; }
    throw std::runtime_error(std::string(message));
}
// 用距离平方比较误差，小于 1e-6 表示两点相距不到 0.001，允许坐标换算产生的舍入差。
bool Near(Vec3 a,Vec3 b) { return Dot(a-b,a-b)<1e-6f; }
// 用已知坐标和盒子做正反转换，检查顶点次序是否正确翻转，避免坐标数值正常但面朝向相反的资源通过。
void MathTests() {
    Check(Near(UeToSim({100,200,300}),{2,3,1}),"coordinate basis");
    Check(Near(SimToUe(UeToSim({-565,17,390})),{-565,17,390}),"inverse mapping");
    Check(Near(UeDirectionToSim({0,0,1}),{0,1,0}),"up vector");
    auto raw=MakeUeBox({45,-120,75},{12,40,25});
    auto wrong=raw;
    for(auto& p:wrong.vertices) p=UeToSim(p);
    Reject([&]{ValidateOutwardConvex(wrong);},"unflipped winding must fail");
    auto good=BakeUeMesh(raw);
    ValidateOutwardConvex(good);
    for(std::size_t i=0;i<good.triangles.size();++i) {
        auto a=raw.triangles[i], b=good.triangles[i];
        Check(b==Triangle{a[0],a[2],a[1]},"each triangle flipped");
    }
    wrong=good; std::swap(wrong.triangles[0][1],wrong.triangles[0][2]);
    Reject([&]{ValidateOutwardConvex(wrong);},"one inward face must fail");
    wrong=good; wrong.triangles.pop_back();
    Reject([&]{ValidateOutwardConvex(wrong);},"open mesh must fail");
    wrong=good; wrong.vertices[0].x=std::numeric_limits<float>::quiet_NaN();
    Reject([&]{ValidateOutwardConvex(wrong);},"nonfinite mesh must fail");
}
// 用小型人工建筑验证支撑方向和接触容差，然后移除地基检查上层是否仍可到达。
// 三块从下到上编号 0、1、2。掩码 1、2、4 分别表示只选中其中一块，6 表示只剩上面两块。
void SupportTests() {
    const std::array<Aabb,3> stack{{{{0,0,0},{1,1,1}},{{0,1.08f,0},{1,2,1}},{{0,2,0},{1,3,1}}}};
    const auto g=SolveSupport(stack);
    Check(g.foundation_mask==1&&g.support_mask[0]==2&&g.support_mask[1]==4,"8cm support graph");
    Check(SupportedMask(6,g)==0,"remove foundation");
    auto bad=stack; bad[1].min.y=1.081f;
    Reject([&]{SolveSupport(bad);},"over-gap rejected");
    bad=stack; bad[2].min.x=3; bad[2].max.x=4;
    Reject([&]{SolveSupport(bad);},"floating isolated part rejected");
    std::array<Aabb,64> many;
    for(unsigned i=0;i<64;++i) many[i]={{float(i),0,0},{float(i)+0.8f,1,1}};
    auto max=SolveSupport(many);
    Check(max.alive_mask==UINT64_MAX&&max.foundation_mask==UINT64_MAX,"64th bit");
    Reject([&]{PieceMask(65);},"65 parts rejected");
}
// 读取示例建筑后模拟移除第一翼的两根柱子，核对只有失去支撑的那一翼倒塌，另一侧仍连着地基。
void SceneTests(const Scene& s) {
    Check(s.buildings.size()==4&&s.flags.size()==3&&s.spawns.size()==2,"greybox counts");
    for(const auto& b:s.buildings) {
        Check(b.pieces.size()>=12&&b.pieces.size()<=24,"piece counts");
        std::vector<Aabb> bounds;
        for(const auto& g:b.pieces) { ValidateOutwardConvex(g.mesh); bounds.push_back(Bounds(g.mesh.vertices)); }
        const auto g=SolveSupport(bounds,b.ground_y);
        Check(SupportedMask(g.alive_mask,g)==g.alive_mask,"zero unsupported pieces");
        // 清掉第 0、1 位后，0x3fc 正好是失去支撑的第 2 至 9 位。另一翼从第 10 位开始。
        Check((g.foundation_mask&3)==3,"first two columns grounded");
        auto remaining=g.alive_mask&~UINT64_C(3);
        const auto supported=SupportedMask(remaining,g);
        Check((remaining&~supported)==UINT64_C(0x3fc),"entire first upper wing collapses, second intact");
        Check(SupportedMask(g.alive_mask&~g.foundation_mask,g)==0,"remove all lower columns");
    }
}

// 用构建目录里的小场景测试文本语法，避免触碰正式地图。每次都覆盖测试副本，错误用例不会互相影响。
void SceneSyntaxTests(const std::filesystem::path& out) {
    std::filesystem::create_directories(out);
    const auto path=out/"syntax.scene";
    auto load=[&](std::string_view source) {
        std::ofstream file(path,std::ios::binary);
        file<<source;
        file.close();
        Check(bool(file),"write test scene");
        return LoadScene(path);
    };

    const auto scene=load(R"(
template pair
box wall 0 0 200 100 200 50 90 # 盒心不动，模拟坐标的宽和高互换
wedge ramp 200 0 50 200 125 50 +x
end
place pair west_ -300 400 0
place pair east_ 300 -400 100
template support
piece post 0 0 200 100 200 50 -90
hullpiece cap 0 0 410 100 100 10
end
building tower 0
place support blue_ 600 0 0
end
template house
building room 0
piece base 0 0 50 100 100 50
end
end
place house north_ 0 700 100
)");
    Check(scene.statics.size()==4 && scene.buildings.size()==2,"template instance counts");
    const auto& wall=scene.statics[0];
    const auto bounds=Bounds(wall.mesh.vertices);
    Check(wall.name=="west_wall" && Near(bounds.min,{3.5f,0,-4}) && Near(bounds.max,{4.5f,4,-2}),
          "rotated world bounds");
    Check(scene.statics[3].name=="east_ramp" && Near(Bounds(scene.statics[3].mesh.vertices).min,{-5.25f,1,3}),
          "second template uses original wedge coordinates");
    const auto& post=scene.buildings[0].pieces[0];
    const auto& room=scene.buildings[1];
    Check(post.name=="blue_post" && post.rotation_z_degrees==-90 && room.name=="north_room" &&
          room.ground_y==1 && room.pieces[0].name=="north_base" &&
          Near(Bounds(room.pieces[0].mesh.vertices).min,{6,1,-1}),"building template position and ground");

    // 直接核对文件里的局部尺寸、角度和支撑边。若把外框尺寸写回，核心就会重复旋转，柱顶也会托不住盖板。
    const auto bytes=EncodeSimMap(scene);
    const auto first=kAssetHeaderSize+4;
    constexpr std::size_t boxSize=29, wedgeSize=14+12*6;
    const auto tower=first+2*(boxSize+wedgeSize);
    const auto pillar=tower+1+8+64*8;
    Check(bytes.size()>=pillar+boxSize,"missing template geometry");
    auto checkBox=[&](std::size_t offset,Vec3 center,float angle) {
        Bytes expected{0};
        PutVec(expected,center); PutVec(expected,{2,0.5f,1}); PutFloat(expected,angle);
        Check(std::equal(expected.begin(),expected.end(),bytes.begin()+offset),"rotated SMAP box layout");
    };
    checkBox(first,{4,2,-3},90);
    checkBox(pillar,{0,2,6},-90);
    Check(bytes[tower+1]==1 && bytes[tower+9]==2,"support graph uses rotated bounds");
    const auto audit=json::Parse(SimMapV2Metadata(scene,{"range","test",{}},0));
    const auto& shapes=audit.at("static_geometry").as<json::Value::Array>("static_geometry");
    Check(shapes[0].at("rotation_z_degrees").number("angle")==90,"rotation in audit JSON");
    // 两面斜墙加一根斜柱是 3 个旋转盒。两道坡和柱顶的 hullpiece 是 3 个凸包。
    // 最右边的点来自独立的房间，最高点来自东墙，可以发现漏算静态物体或楼内构件的错误。
    const auto& summary = audit.at("summary");
    Check(summary.at("rotated_box_count").number("rotated_box_count") == 3 &&
          summary.at("hull_count").number("hull_count") == 3 &&
          summary.at("max_support_depth").number("max_support_depth") == 2, "scene summary counts");
    auto checkCorner = [&](const char* key, Vec3 expected) {
        const auto& v = summary.at(key).as<json::Value::Array>(key);
        Check(v.size() == 3 && std::abs(v[0].number(key) - expected.x) < 1e-5 &&
              std::abs(v[1].number(key) - expected.y) < 1e-5 &&
              std::abs(v[2].number(key) - expected.z) < 1e-5, key);
    };
    checkCorner("bounds_min_m", {-5.25f, 0, -4});
    checkCorner("bounds_max_m", {8, 5, 7});

    // 四个方向挨个查坡顶的两个点，再用叉积确认每个面的法线都背向内部。
    const auto ramps=load(R"(
wedge a 0 0 50 200 100 50 +x
wedge b 0 0 50 200 100 50 -x
wedge c 0 0 50 200 100 50 +y
wedge d 0 0 50 200 100 50 -y
)");
    const auto encoded=EncodeSimMap(ramps);
    Check(ramps.statics.size()==4 && encoded.size()==first+4*wedgeSize,"four wedges");
    const auto noBuildings = json::Parse(SimMapV2Metadata(ramps, {"range", "test", {}}, 0));
    Check(noBuildings.at("summary").at("max_support_depth").number("depth") == 0, "no support layers");
    for (std::size_t i=0;i<4;++i) {
        const auto start=first+i*wedgeSize;
        const auto& m=ramps.statics[i].mesh;
        Check(encoded[start]==1 && encoded[start+13]==6 && m.vertices.size()==6 && m.triangles.size()==8,
              "wedge hull layout");
        ValidateOutwardConvex(m);
        Vec3 center{};
        unsigned high=0;
        for (auto p:m.vertices) {
            center=center+p;
            if (p.y==1) {
                ++high;
                const float sign=i%2 ? -1.0f : 1.0f;
                Check(i<2 ? p.z==2*sign : p.x==sign,"wedge uphill axis");
            } else Check(p.y==0,"wedge base height");
        }
        Check(high==2,"wedge high edge");
        center=center*(1.0f/6);
        for (auto t:m.triangles) {
            const auto a=m.vertices[t[0]];
            const auto normal=Cross(m.vertices[t[1]]-a,m.vertices[t[2]]-a);
            Check(Dot(normal,center-a)<0,"inward wedge face");
        }
    }
    Check(EncodeSimMap(load("box b 0 0 0 10 20 30\n"))==EncodeSimMap(load("box b 0 0 0 10 20 30 0\n")),
          "omitted rotation must equal zero");
    EncodeSimMap(load("box a 0 0 0 10 20 30 -360\nbox b 0 0 0 10 20 30 360\n"));
    for (const auto* bad:{"box b 0 0 0 1 1 1 nan","box b 0 0 0 1 1 1 -360.1","box b 0 0 0 1 1 1 361",
                          "box b 0 0 0 1 1 1 45 extra","building b 0\npiece p 0 0 1 1 1 1 inf\nend",
                          "wedge w 0 0 0 1 1 1 +z","wedge w 0 0 0 1 1 1","wedge w 0 0 0 1 0 1 -x",
                          "template a\nbox b 0 0 0 1 1 1","template a\nend","template a\ntemplate b\nend\nend",
                          "template a\nbox b 0 0 0 1 1 1\nend\ntemplate a\nbox x 0 0 0 1 1 1\nend",
                          "place unknown p 0 0 0","template a\npiece p 0 0 0 1 1 1\nend\nplace a p 0 0 0",
                          "template a\nbox b 0 0 0 1 1 1\nend\nbuilding q 0\nplace a p 0 0 0\nend",
                          "template a\nbox b 0 0 0 1 1 1\nend\nplace a p 0 0",
                          "template a\nbox b 0 0 0 1 1 1\nend\nplace a p 0 0 nan"})
        Reject([&]{load(bad);},bad);
}

// 直接写的汉字和转义写法应该得到同样的文字。再把特殊符号写出、读回，确认引号等没有截断字符串。
void JsonTests() {
    auto sample = json::Parse(R"({"name":"\u6e2f\u53e3\ud83d\ude80","n":-2.5e+2,"t":"\"\\\/\b\f\n\r\t","b":true})");
    const auto text = json::Dump(sample);
    Check(json::Dump(json::Parse(text)) == text, "JSON escape round trip");
    // 去掉排版空白后，字符串里的空格、引号和控制字符仍要能原样读回。
    Check(json::Dump(json::Parse(json::Dump(sample, true))) == text, "compact JSON escape round trip");
    constexpr auto compact = R"({"a":[1,2,{"b":"保留 空格"}],"z":null})";
    const auto minimal = json::Dump(json::Parse(compact), true);
    Check(minimal == compact || minimal == std::string(compact) + '\n', "compact JSON whitespace");
    Check(sample.at("name").as<std::string>("name") == "港口\xf0\x9f\x9a\x80", "JSON Unicode");
    Check(sample.at("n").number("n") == -250, "JSON exponent");
    Check(sample.at("t").as<std::string>("t") == "\"\\/\b\f\n\r\t", "JSON escapes");
    Reject([&]{ sample.at("b").number("b"); }, "boolean used as number");
    Reject([&]{ sample.at("missing"); }, "missing JSON field");
    for (auto invalid : {"", "01", "+1", "1.", "-.1", "1e", "1e999", "NaN", "[1,]", "[1 2]",
                         R"({"a":1,"\u0061":2})", R"({"a":null,})", "true false", "null#comment",
                         R"("\uD800")", R"("\udc01")", R"("\x20")", R"("\u12zy")",
                         "\"raw\nnewline\"", "\"\xc0\x80\"", "\"\xe0\x81\x80\"", "\"\xed\xa0\x80\"",
                         "\"\xf4\x90\x80\x80\"", "\"\xe4\xb8\""}) {
        Reject([&]{ json::Parse(invalid); }, "invalid JSON accepted");
    }
    Reject([]{ json::Parse(std::string(70,'[') + std::string(70,']')); }, "deep JSON");
}

// 直接调用共享头的两个入口。反向用例每次都重新加文件头和 CRC，确保真正检查了正文。
void SharedMapTests() {
    bf_format::SmapData map{};
    const auto parse = [&](const Bytes& body, std::uint16_t version = bf_format::kSmapVersionV1) {
        const auto bytes = Wrap(bf_format::kSmapMagic, 0, body, version);
        return bf_format::ParseSmap(std::as_bytes(std::span(bytes)), map);
    };
    Check(!bf_format::ParseSmap(nullptr, 100, map), "SMAP null buffer");

    // 用同一块内存先读 v2 再读 v1，检查 v1 不会带上上一张地图的标记。
    Scene scene;
    scene.flags.push_back({"港口", {1, 2, 3}, 6});
    const auto bytes = EncodeSimMapV2(scene, {"dock_1-a", "mode", {{1, {2, 3, 4}}}});
    Check(bf_format::ParseSmap(bytes.data(), bytes.size(), map) && map.format_version == 2 &&
          map.flag_count == 1 && std::string_view(map.flags[0].name) == "港口" &&
          map.local_spawn_count == 1 && map.local_spawns[0].position.z == 4, "SMAP pointer input");
    Check(parse({0,0,0,0}) && map.format_version == 1 && map.flag_count == 0 &&
          map.local_spawn_count == 0 && map.theme_id[0] == 0, "SMAP clear old metadata");
    auto header = Wrap(bf_format::kSmapMagic, 1, {0,0,0,0});
    Check(!bf_format::ParseSmap(header.data(), header.size(), map), "SMAP nonzero reserved field");
    header[6] = 0;
    header[0] = 'X';
    Check(!bf_format::ParseSmap(header.data(), header.size(), map), "SMAP bad magic");
    Check(!parse({0,0,0,0}, 3), "SMAP unknown version");
    Check(!parse({0,0,0,0,1,'A',1,'m',0,0,0}, 2), "SMAP uppercase theme");
    Check(!parse({0,0,0,0,1,'x',1,'m',0,0}, 2), "SMAP missing spawn count");
    Check(!parse({0,0,0,0,1,'x',1,'m',0,0,0,1}, 2), "SMAP trailing byte");
    auto badName = Bytes(bytes.begin() + kAssetHeaderSize, bytes.end());
    // 两个标识各有一个长度字节，紧接着是旗点数量、名字长度和名字正文。
    const std::size_t modeOffset = 4 + 1 + badName[4];
    const std::size_t nameOffset = modeOffset + 1 + badName[modeOffset] + 2;
    badName[nameOffset] = 0xff;
    Check(!parse(badName, 2), "SMAP invalid UTF-8");

    // 先生成四个顶点的合法凸包，再改坏顶点数量或坐标。
    Bytes hull{1,0,0,0,1};
    PutVec(hull, {});
    const auto countOffset = hull.size();
    Put(hull, 4, 1);
    for (Vec3 v : {Vec3{}, Vec3{1,0,0}, Vec3{0,1,0}, Vec3{0,0,1}}) PutVec(hull, v);
    Check(parse(hull) && map.geometry[0].vertex_count == 4, "SMAP four vertices");
    hull[countOffset] = 3;
    hull.resize(countOffset + 1 + 3 * 12);
    Check(!parse(hull), "SMAP too few vertices");
    hull[countOffset] = 33;
    hull.resize(countOffset + 1 + 33 * 12);
    Check(!parse(hull), "SMAP too many vertices");
    hull[countOffset] = 4;
    hull.resize(countOffset + 1 + 4 * 12 - 4);
    PutFloat(hull, std::numeric_limits<float>::infinity());
    Check(!parse(hull), "SMAP infinite coordinate");

    // 地基托住上层盒子。断开唯一的支撑、引用不存在的构件、填入未用行都应失败。
    Bytes building{0,0,1,0,2};
    Put(building, 1, 8);
    const auto rows = building.size();
    building.resize(rows + 8 * bf_format::kMaxBuildingPieces);
    building[rows] = 2;
    for (int i = 0; i < 2; ++i) {
        Put(building, 0, 1);
        PutVec(building, {0, float(1 + 2 * i), 0});
        PutVec(building, {1, 1, 1});
        PutFloat(building, 0);
    }
    Check(parse(building), "SMAP connected support graph");
    building[rows] = 0;
    Check(!parse(building), "SMAP disconnected support graph");
    building[rows] = 6;
    Check(!parse(building), "SMAP invalid support bit");
    building[rows] = 2;
    building[rows + 2 * 8] = 1;
    Check(!parse(building), "SMAP nonzero unused support row");
}

// v2 的几何必须与旧版逐字节相同。用一张空图核对三个空表也各自占一个计数字节。
void MapV2Tests(const Scene& scene, const std::filesystem::path& out) {
    MapV2Meta meta{"rotterdam_harbor", "conquest_standard", {{1, {1, 0.1f, 2}}}};
    const auto old = EncodeSimMap(scene);
    const auto bytes = EncodeSimMapV2(scene, meta);
    Check(bytes.size() > old.size() && bytes[4] == 2 && bytes[5] == 0 && bytes[6] == 0 && bytes[7] == 0,
          "SMAP v2 version and reserved field");
    Check(std::equal(old.begin() + kAssetHeaderSize, old.end(), bytes.begin() + kAssetHeaderSize),
          "SMAP v1 geometry prefix");
    const auto empty = EncodeSimMapV2({}, {"x", "y", {}});
    Check(Bytes(empty.begin() + kAssetHeaderSize, empty.end()) == Bytes{0,0,0,0,1,'x',1,'y',0,0,0},
          "SMAP v2 empty tables");

    // 直接写单图的接口也要覆盖。放在单独子目录中，以免混进命令行打包的目录。
    std::filesystem::create_directories(out);
    WriteSimMapV2(scene, meta, out / "unit.simmap", out / "unit.json");
    std::ifstream file(out / "unit.simmap", std::ios::binary);
    Check(Bytes(std::istreambuf_iterator<char>{file}, {}) == bytes, "SMAP v2 file output");
    const auto audit = json::Read(out / "unit.json");
    Check(audit.at("format").as<std::string>("format") == "SMAP v2" &&
          audit.at("local_spawns").as<json::Value::Array>("local_spawns").size() == 1, "v2 metadata");

    // 先验证最大合法数量，然后每次只改变一个字段，这样能知道是哪条限制生效了。
    Scene limit;
    limit.flags.resize(8, {std::string(16, 'A'), {}, 6});
    limit.spawns.resize(16, {1, {}, {1, 1, 1}});
    meta.theme_id.assign(64, 'a');
    meta.default_mode.assign(64, 'm');
    meta.local_spawns.resize(64);
    EncodeSimMapV2(limit, meta);
    auto reject = [&](auto change) {
        auto s = limit;
        auto m = meta;
        change(s, m);
        Reject([&]{ EncodeSimMapV2(s, m); }, "invalid SMAP v2 input");
    };
    reject([](Scene&, MapV2Meta& m){ m.theme_id = "Bad"; });
    reject([](Scene&, MapV2Meta& m){ m.theme_id += "a"; });
    reject([](Scene&, MapV2Meta& m){ m.default_mode.clear(); });
    reject([](Scene&, MapV2Meta& m){ m.local_spawns.resize(65); });
    reject([](Scene&, MapV2Meta& m){ m.local_spawns[0].team = 2; });
    reject([](Scene&, MapV2Meta& m){ m.local_spawns[0].pos_sim_m.x = std::numeric_limits<float>::infinity(); });
    reject([](Scene& s, MapV2Meta&){ s.flags.push_back(s.flags[0]); });
    reject([](Scene& s, MapV2Meta&){ s.flags[0].name += "B"; });
    reject([](Scene& s, MapV2Meta&){ s.flags[0].radius = 0; });
    reject([](Scene& s, MapV2Meta&){ s.spawns.push_back(s.spawns[0]); });
    reject([](Scene& s, MapV2Meta&){ s.spawns[0].half_extent.z = 0; });
}

// 用二进制模式逐字节比对，包括文件头和 JSON 文本。仅仅通过 CRC 校验不能证明和原件相同。
void CheckIdentical(const std::filesystem::path& generated, const std::filesystem::path& reference) {
    const auto size = std::filesystem::file_size(reference);
    std::ifstream actual(generated, std::ios::binary);
    std::ifstream expected(reference, std::ios::binary);
    if (!actual || !expected || std::filesystem::file_size(generated) != size)
        throw std::runtime_error("missing or different size: " + generated.string());
    for (std::uintmax_t i = 0; i < size; ++i) {
        if (actual.get() != expected.get() || !actual || !expected)
            throw std::runtime_error(generated.string() + " differs at byte " + std::to_string(i));
    }
}
} // namespace

// CTest 传入场景和仓库成品目录。把成品当作只读样本，既能测到真实写盘流程，也能发现格式漂移。
int main(int argc,char** argv) {
    try {
        MathTests(); SupportTests(); JsonTests(); SharedMapTests();
        // ECMA-182 的已知答案独立于场景，可先排除 CRC 实现本身出错。
        constexpr std::string_view check="123456789";
        Check(Crc64({reinterpret_cast<const std::uint8_t*>(check.data()),check.size()})==UINT64_C(0x6c40df5f0b497347),"CRC64 ECMA check");
        if(argc!=1&&argc!=3) throw std::runtime_error("usage: test_asset_baker [scene output-directory]");
        const std::filesystem::path source=argc==3?argv[1]:BF_DEFAULT_SCENE;
        const std::filesystem::path requested = argc == 3 ? argv[2] : BF_DEFAULT_OUTPUT;
        const std::filesystem::path reference = BF_DEFAULT_OUTPUT;
        // 手动指定其他目录仍可单独导出。默认路径和指向同一目录的别名都要保护。
        const bool compare = requested == reference ||
            (std::filesystem::exists(requested) && std::filesystem::exists(reference) &&
             std::filesystem::equivalent(requested, reference));
        const auto out = compare ? std::filesystem::absolute(argv[0]).parent_path() / "baker_test_output"
                                 : requested;
        const auto s=LoadScene(source); SceneTests(s);
        SceneSyntaxTests(out / "unit_scene");
        MapV2Tests(s, out / "unit_v2");
        auto anim=MakeTacticalSource();
        // 在落盘前先覆盖动作数量、零半径和重合端点等边界；写出的文件随后交给独立校验器与真正的核心解码器。
        const auto bytes=EncodeSimAnim(anim);
        Check(bytes.size()>EncodeSimAnim(anim,true).size(),"seven action export");
        auto invalid=anim; invalid[0][0][0].radius=0;
        Reject([&]{EncodeSimAnim(invalid);},"zero radius rejected");
        invalid=anim; invalid[0][0][0].a=invalid[0][0][0].b;
        Reject([&]{EncodeSimAnim(invalid);},"zero segment rejected");
        std::filesystem::create_directories(out);
        WriteSimMap(s,out/"rotterdam_greybox.simmap",out/"rotterdam_greybox.json");
        WriteSimAnim(anim,out/"bf_tactical.simanim");
        WriteSimAnim(anim,out/"bf_tactical_legacy.simanim",true);
        if (compare) {
            for (const auto* name : {"rotterdam_greybox.simmap", "rotterdam_greybox.json",
                                     "bf_tactical.simanim", "bf_tactical_legacy.simanim"})
                CheckIdentical(out / name, reference / name);
            std::cout << "PASS: all four files match the reference byte for byte in " << out << '\n';
        }
        std::cout<<"PASS: inverse axes, no-flip rejection, every flipped face outward, "
                    "four support/collapse graphs, CRC64 and 7x10 capsule export\n";
        return 0;
    } catch(const std::exception& e) { std::cerr<<"FAIL: "<<e.what()<<'\n'; return 1; }
}
