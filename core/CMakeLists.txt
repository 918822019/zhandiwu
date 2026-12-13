# sim_core 是 C++ 静态库。服务器和测试把它链接进自己的程序；UE 使用的 bf_core 动态库在上一级 CMakeLists.txt 中组装。
add_library(sim_core STATIC
    include/sim/ballistics.hpp
    include/sim/client_predictor.hpp
    include/sim/deterministic_math.hpp
    include/sim/remote_interpolator.hpp
    include/sim/sim_anim_library.hpp
    include/sim/sim_map.hpp
    include/sim/sim_world.hpp
    include/sim/types.hpp
    include/sim/weapon_catalog.hpp
    src/assets/binary.hpp
    src/assets/map_collision.hpp
    src/assets/map_data.hpp
    src/assets/sim_anim_library.cpp
    src/assets/sim_map.cpp
    # 静态库与链接它的 bf_core 共用同一个武器包解码器。
    src/assets/weapon_catalog.cpp
    src/client/client_predictor.cpp
    src/client/client_vault_hint.cpp
    src/client/client_vault_hint.hpp
    src/client/player_presentation.hpp
    src/client/remote_interpolator.cpp
    src/math/deterministic_math.cpp
    # 世界只负责安排执行顺序。四个子系统在同一目标里使用相同的浮点和物理设置。
    src/world/sim_world.cpp
    src/world/ballistic_collision.cpp
    src/world/ballistic_collision.hpp
    src/world/jolt_physics_host.cpp
    src/world/jolt_physics_host.hpp
    src/world/character_locomotion.cpp
    src/world/character_locomotion.hpp
    src/world/combat_ballistics.cpp
    src/world/combat_ballistics.hpp
    src/world/tactical_rules.cpp
    src/world/tactical_rules.hpp
)

# PUBLIC 使链接 sim_core 的目标也能找到 sim/ 下的公共头。源码树内使用当前 include 目录，INSTALL_INTERFACE 写的是安装后对应的相对路径。
target_include_directories(sim_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# Link Jolt PRIVATE so Jolt headers/macros never leak to downstream consumers (e.g., future UE5 module)
# Jolt 是实现角色碰撞的物理库。这里设为 PRIVATE，让使用模拟公共头的代码不必处理 Jolt 的头文件和编译宏。
target_link_libraries(sim_core PUBLIC bf_format PRIVATE Jolt)

# Enforce deterministic floating-point rules (FMA off, precise FP) on core and its consumers
# 把根工程规定的浮点选项应用到模拟及使用它的目标，使双方编译同一套数学操作时使用相同约束。
sim_apply_deterministic_fp(sim_core)

if(MSVC)
    target_compile_options(sim_core PRIVATE /W4)
else()
    target_compile_options(sim_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

# OBJECT 库只编译一次。客户端和无头测试都能使用网络功能，专用服务器无需带上客户端入口。
add_library(bf_client_runtime OBJECT
    include/sim_ffi.h
    src/ffi/coord_export.cpp
    src/ffi/coord_export.hpp
    src/ffi/local_match_host.cpp
    src/ffi/local_match_host.hpp
    src/ffi/reload_serializer.cpp
    src/ffi/reload_serializer.hpp
    src/ffi/client_runtime.cpp
    src/ffi/client_runtime.hpp
    src/ffi/client_ffi_exports.cpp
)
target_compile_definitions(bf_client_runtime PRIVATE BF_CORE_NETWORK=1)
target_include_directories(bf_client_runtime PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(bf_client_runtime PUBLIC sim_core net_transport)
sim_apply_deterministic_fp(bf_client_runtime)
if(MSVC)
    target_compile_options(bf_client_runtime PRIVATE /W4)
else()
    target_compile_options(bf_client_runtime PRIVATE -Wall -Wextra -Wpedantic)
endif()
