# 从这里配置原生工程。cmake -S . -B build 在 build 目录生成构建规则，cmake --build build 才会编译。下文每个可执行程序或库都有自己的目标名，可以用 --target 单独构建。
cmake_minimum_required(VERSION 3.21)
project(Phase1JoltCharacterCore VERSION 0.1.0 LANGUAGES CXX)

# ==============================================================================
# 1. Pure C++20 Standard (No compiler-specific GNU extensions)
# ==============================================================================
# 要求编译器支持标准 C++20。使用 Ninja 等支持的生成器时，还会生成 compile_commands.json，方便编辑器按真实编译参数解析源文件。
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ==============================================================================
# 2. Cross-Platform Deterministic Floating-Point Helper (Disable FMA)
#    Must be applied consistently to BOTH Jolt and all simulation targets.
# ==============================================================================
# 预测和重放都需要两次计算尽可能产生相同结果。乘法与加法合并为一条指令时可能少一次舍入，下面按编译器控制这种浮点优化。
function(sim_apply_deterministic_fp target_name)
    if(MSVC)
        if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # clang-cl on Windows
            target_compile_options(${target_name} PUBLIC /fp:precise -clang:-ffp-contract=off)
        else()
            # MSVC cl.exe (/fp:precise disables FMA contraction unless /fp:contract is given)
            target_compile_options(${target_name} PUBLIC /fp:precise)
        endif()
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        # Clang / AppleClang on Linux & macOS
        target_compile_options(${target_name} PUBLIC -ffp-model=precise -ffp-contract=off)
    elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # GCC on Linux
        target_compile_options(${target_name} PUBLIC -ffp-contract=off -fno-fast-math)
    endif()
endfunction()

# ==============================================================================
# 3. Third-Party: Jolt Physics (Deterministic Mode ON, FMA OFF)
# ==============================================================================
# Force Jolt's cross-platform deterministic build & explicitly turn off FMADD
# Jolt 也要使用约定好的浮点模式。这里选用单精度，禁用融合乘加，减少同一输入在预测、重放和服务器计算中因舍入差异而分岔的机会。
set(CROSS_PLATFORM_DETERMINISTIC ON  CACHE BOOL "Cross platform deterministic simulation" FORCE)
set(USE_FMADD                    OFF CACHE BOOL "Disable FMA instructions for determinism" FORCE)
set(DOUBLE_PRECISION             OFF CACHE BOOL "Use single-precision Real" FORCE)
# 这里的 MinGW 工具链不能对 Jolt 使用链接时优化，按常规 Release 选项编译静态库。
if(MINGW)
    set(INTERPROCEDURAL_OPTIMIZATION OFF)
endif()

# Disable Jolt standalone samples/tests to keep build minimal & fast
# 这些开关仅跳过 Jolt 自带的示例与测试。本项目自己的验收在本文件后半段以及网络子目录注册。
set(TARGET_UNIT_TESTS            OFF CACHE BOOL "" FORCE)
set(TARGET_HELLO_WORLD           OFF CACHE BOOL "" FORCE)
set(TARGET_PERFORMANCE_TEST      OFF CACHE BOOL "" FORCE)
set(TARGET_SAMPLES               OFF CACHE BOOL "" FORCE)
set(TARGET_VIEWER                OFF CACHE BOOL "" FORCE)

# Use dynamic MSVC CRT (/MD, /MDd) on Windows so `sim_core` remains directly linkable into UE5 later
set(USE_STATIC_MSVC_RUNTIME_LIBRARY OFF CACHE BOOL "Use dynamic MSVC runtime" FORCE)

# Support offline/vendored Jolt via JOLT_SOURCE_DIR or third_party/JoltPhysics, otherwise FetchContent
# Jolt 源码依次从指定目录、仓库的 third_party 目录、GitHub 固定版本寻找。离线环境可用 -DJOLT_SOURCE_DIR=本机源码路径，目录下应有 Build/CMakeLists.txt。
set(JOLT_SOURCE_DIR "" CACHE PATH "Optional local path to JoltPhysics root directory")

include(FetchContent)
if(JOLT_SOURCE_DIR AND EXISTS "${JOLT_SOURCE_DIR}/Build/CMakeLists.txt")
    message(STATUS "[sim] Using local JoltPhysics from JOLT_SOURCE_DIR: ${JOLT_SOURCE_DIR}")
    FetchContent_Declare(
        JoltPhysics
        SOURCE_DIR "${JOLT_SOURCE_DIR}"
        SOURCE_SUBDIR "Build"
    )
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JoltPhysics/Build/CMakeLists.txt")
    message(STATUS "[sim] Using vendored JoltPhysics in third_party/JoltPhysics")
    FetchContent_Declare(
        JoltPhysics
        SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/JoltPhysics"
        SOURCE_SUBDIR "Build"
    )
else()
    message(STATUS "[sim] Fetching JoltPhysics v5.2.0 from GitHub...")
    FetchContent_Declare(
        JoltPhysics
        GIT_REPOSITORY https://github.com/jrouwe/JoltPhysics.git
        GIT_TAG        v5.2.0
        GIT_SHALLOW    TRUE
        SOURCE_SUBDIR  "Build"
    )
endif()

# 把 Jolt 纳入当前构建后，才可以读取并调整它的源文件列表。下方补丁产生在构建目录，不写入下载或手工指定的 Jolt 源码。
FetchContent_MakeAvailable(JoltPhysics)
include(cmake/JoltBodyReuse.cmake)
sim_enable_jolt_body_reuse()

# ==============================================================================
# 4. Pure C++20 Simulation Core & Headless Console Runner
# ==============================================================================
# MSVC otherwise reads UTF-8 source and headers using the system code page.
if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

# 除了 C++ 模拟，还要用 C 编译器检查对外接口。CTest 提供 BUILD_TESTING 选项。位置无关代码让静态库中的对象也能链接到共享库。
enable_language(C)
include(CTest)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set_target_properties(Jolt PROPERTIES POSITION_INDEPENDENT_CODE ON)
# 共享格式只有头文件。链接这个目标即可找到读写地图、装备和校验值的代码。
add_library(bf_format INTERFACE)
target_include_directories(bf_format INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/shared/include")
target_compile_features(bf_format INTERFACE cxx_std_20)

add_subdirectory(core)
add_subdirectory(core/net_transport)

# 宿主公共控制平面（文件读取、轻量 JSON 与 HTTP 客户端），供独服、查看器与全栈验收共用。
add_library(bf_room_control STATIC apps/common/room_control.cpp)
target_include_directories(bf_room_control PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/apps/common")
if(WIN32)
    target_link_libraries(bf_room_control PUBLIC winhttp)
endif()

# 宿主模拟辅助工具（出生点计算与巡逻机器人脚本），与模拟核心保持一致的确定性浮点规则。
add_library(bf_app_sim_helpers STATIC
    apps/common/map_spawns.cpp
    apps/common/patrol.cpp
)
target_include_directories(bf_app_sim_helpers PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/apps/common")
target_link_libraries(bf_app_sim_helpers PUBLIC sim_core)
sim_apply_deterministic_fp(bf_app_sim_helpers)

# 独立服务器权威控制器，封装步进、输入兜底与增量快照广播，供独服、64 人压测和会话集成测试共用。
add_library(bf_dedi_authority STATIC apps/dedi_svr/game_authority.cpp)
target_include_directories(bf_dedi_authority PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/apps/dedi_svr")
target_link_libraries(bf_dedi_authority PUBLIC bf_app_sim_helpers sim_core net_transport)
sim_apply_deterministic_fp(bf_dedi_authority)

# 无头测试程序只跑模拟和断言，适合先验证安装和阅读主循环。它也复用了对局所需的核心与传输代码。
add_executable(headless_bots
    apps/headless_bots/test_main.cpp
    apps/headless_bots/allocation_window.cpp
    apps/headless_bots/prediction_sandbox.cpp
    apps/headless_bots/slots_interp_check.cpp
    apps/headless_bots/ballistics_rewind_check.cpp
    apps/headless_bots/destruction_ffi_check.cpp
    apps/headless_bots/net_64p_check.cpp
    apps/headless_bots/tactical_gameplay_check.cpp
    apps/headless_bots/tactical_damage_check.cpp
    apps/headless_bots/tactical_impact_bot_check.cpp
    apps/headless_bots/tactical_loadout_check.cpp
)
# allocation_window.cpp 要直接统计 Jolt 的内存分配，测试程序因此单独依赖 Jolt。
target_link_libraries(headless_bots PRIVATE bf_client_runtime bf_dedi_authority sim_core net_transport Jolt)
sim_apply_deterministic_fp(headless_bots)

# 用 C 编译一个真正包含公共头文件的调用方，检查接口能否被纯 C 使用。OBJECT 目标只产出目标文件，下面把它链接进 headless_bots。
add_library(sim_ffi_c99_check OBJECT apps/headless_bots/ffi_c99_check.c)
target_include_directories(sim_ffi_c99_check PRIVATE core/include)
if(MSVC)
    target_compile_options(sim_ffi_c99_check PRIVATE /TC)
else()
    set_target_properties(sim_ffi_c99_check PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
    target_compile_options(sim_ffi_c99_check PRIVATE -pedantic-errors -Wall -Wextra -Werror)
endif()
target_link_libraries(headless_bots PRIVATE sim_ffi_c99_check)

# Keep the MinGW runtime next to the executables so CLion and Explorer can
# start them without depending on the user's system PATH.
# MinGW 编译的程序可能在启动时需要额外的 DLL。每次目标构建完成后，从所用编译器的目录取实际存在的运行库，放到该目标旁边，避免依赖机器上的 PATH。
function(sim_copy_mingw_runtime target_name)
    if(WIN32 AND MINGW)
        get_filename_component(mingw_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
        foreach(runtime_dll libgcc_s_seh-1.dll libstdc++-6.dll libwinpthread-1.dll)
            if(EXISTS "${mingw_bin_dir}/${runtime_dll}")
                add_custom_command(TARGET ${target_name} POST_BUILD
                    COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${mingw_bin_dir}/${runtime_dll}" "$<TARGET_FILE_DIR:${target_name}>"
                    VERBATIM)
            endif()
        endforeach()
    endif()
endfunction()
sim_copy_mingw_runtime(headless_bots)

# 专用服务器是独立进程，负责权威模拟与网络通信，不创建游戏窗口。Windows 下通过 bf_room_control 链接 WinHTTP 访问大厅接口。
add_executable(bf_dedi_svr apps/dedi_svr/bf_dedi_svr.cpp)
target_link_libraries(bf_dedi_svr PRIVATE bf_dedi_authority bf_room_control sim_core net_transport)
sim_apply_deterministic_fp(bf_dedi_svr)
sim_copy_mingw_runtime(bf_dedi_svr)

# 动态库和无头测试共用同一批已编译的客户端代码。Windows 仍按 .def 清单导出 C 函数。
add_library(bf_core SHARED)
target_include_directories(bf_core PUBLIC core/include)
target_link_libraries(bf_core PRIVATE bf_client_runtime sim_core net_transport)
sim_apply_deterministic_fp(bf_core)
if(WIN32)
    target_sources(bf_core PRIVATE core/bf_core.def)
    set_target_properties(bf_core PROPERTIES PREFIX "")
endif()
if(MINGW)
    # Shadow-copy time is proportional to image size. Keep debug sections in
    # Debug/RelWithDebInfo, strip them from the distributable Release DLL.
    target_link_options(bf_core PRIVATE "$<$<CONFIG:Release>:-s>")
endif()
sim_copy_mingw_runtime(bf_core)
if(MINGW)
    # 把这些 MinGW 测试程序和模拟 DLL 输出到与服务器相同的目录，运行时可以找到同目录下的依赖。只调整本次配置实际创建的目标。
    foreach(target test_game_session test_track_a test_track_b test_track_c test_track_d mock_bf_core_dll mock_bf_core_dll_v2)
        if(TARGET ${target})
            set_target_properties(${target} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:bf_dedi_svr>")
        endif()
    endforeach()
endif()

# Raylib 是这个轻量调试窗口的绘图库。这里开启它可以观察同一核心的输出，UE 工程有独立的构建入口。
option(SIM_BUILD_VIEWER "Build the Raylib debug viewer" OFF)
if(SIM_BUILD_VIEWER)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    # 优先使用仓库 third_party/raylib 离线源码，避免构建目录之间互相硬编码依赖。
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/raylib/CMakeLists.txt")
        message(STATUS "[sim] Using vendored raylib in third_party/raylib")
        FetchContent_Declare(raylib
            SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/raylib")
    else()
        FetchContent_Declare(raylib
            GIT_REPOSITORY https://github.com/raysan5/raylib.git
            GIT_TAG 5.5
            GIT_SHALLOW TRUE)
    endif()
    FetchContent_MakeAvailable(raylib)
    # 入口只协调一帧的顺序。会话、键鼠、声画反馈、目录主题和界面各自编译，地图与装备共用公开格式。
    add_executable(sim_viewer
        apps/viewer/debug_viewer.cpp
        apps/viewer/ffi_sandbox.cpp
        apps/viewer/viewer_audio.cpp
        apps/viewer/viewer_content.cpp
        apps/viewer/viewer_feedback.cpp
        apps/viewer/viewer_glyphs.cpp
        apps/viewer/viewer_hud.cpp
        apps/viewer/viewer_input.cpp
        apps/viewer/viewer_lobby.cpp
        apps/viewer/viewer_menu.cpp
        apps/viewer/viewer_session.cpp
        apps/viewer/viewer_tactical_map.cpp
        apps/viewer/viewer_theme.cpp
        apps/viewer/viewer_window_check.cpp
        apps/viewer/viewer_world_render.cpp
    )
    target_link_libraries(sim_viewer PRIVATE bf_app_sim_helpers bf_room_control sim_core raylib net_transport bf_format)
    # 这里只声明构建顺序，确保构建查看器时也得到核心动态库。查看器运行时自行加载它，能在进程内更换核心。
    add_dependencies(sim_viewer bf_core)
    sim_apply_deterministic_fp(sim_viewer)
    sim_copy_mingw_runtime(sim_viewer)
endif()

# 以下将测试程序登记给 CTest。先完成构建，再用 ctest --test-dir build -N 查看当前配置注册的名称，去掉 -N 即可运行。
if(BUILD_TESTING)
    # 会话集成测试链接完整网络库与权威控制器，并读取烘焙地图核对小队换人后的战绩。
    add_executable(test_game_session tests/test_game_session.cpp)
    target_link_libraries(test_game_session PRIVATE bf_dedi_authority bf_room_control net_transport sim_core)
    target_compile_definitions(test_game_session PRIVATE
        SESSION_TEST_MAP="${CMAKE_CURRENT_SOURCE_DIR}/cooked_sim_data/maps/proving_ground.simmap")
    sim_apply_deterministic_fp(test_game_session)
    sim_copy_mingw_runtime(test_game_session)
    if(MINGW)
        set_target_properties(test_game_session PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:bf_dedi_svr>")
    endif()
    add_test(NAME session.integration COMMAND test_game_session)

    add_executable(local_match_smoke tests/local_match_smoke.cpp)
    target_link_libraries(local_match_smoke PRIVATE bf_core)
    add_test(NAME integration.local_match COMMAND local_match_smoke)
    # 本地对局按相对路径读取 cooked_sim_data 中的地图和动画，所以这项测试从源码根目录启动。UE 的 BfClient.Build.cs 则另行登记资产，将它们随客户端部署。
    set_tests_properties(integration.local_match PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")

    add_executable(udp_duel_check tests/udp_duel_check.cpp)
    target_link_libraries(udp_duel_check PRIVATE net_transport)
    add_dependencies(udp_duel_check bf_core bf_dedi_svr)
    sim_copy_mingw_runtime(udp_duel_check)
    # 单纯编译 UDP 验收程序还没有启动对局。找到 Python 后，CTest 才能通过脚本拉起服务器、传入核心库路径并协调客户端。
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME integration.udp_duel COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_udp_duel.py"
            $<TARGET_FILE:bf_dedi_svr> $<TARGET_FILE:udp_duel_check> $<TARGET_FILE:bf_core>)
        set_tests_properties(integration.udp_duel PROPERTIES TIMEOUT 40)
        # 窗口验收默认关闭。它既需要编译 sim_viewer，又需要打开这个测试选项。RUN_SERIAL 让它独占本次 CTest 调度，TIMEOUT 按秒限制运行时间。
        option(SIM_TEST_VIEWER_WINDOWS "Open two rendered windows and replay F5 in CTest" OFF)
        if(TARGET sim_viewer AND SIM_TEST_VIEWER_WINDOWS)
            add_test(NAME integration.viewer_windows COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_udp_duel.py"
                $<TARGET_FILE:bf_dedi_svr> $<TARGET_FILE:sim_viewer> --windows)
            set_tests_properties(integration.viewer_windows PROPERTIES TIMEOUT 40 RUN_SERIAL TRUE)
            if(WIN32)
                add_test(NAME integration.viewer_cooked_offline COMMAND $<TARGET_FILE:sim_viewer> --startup-check)
                add_test(NAME integration.viewer_lobby COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_viewer_lobby.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/platform/bin/platform_srv.exe" $<TARGET_FILE:sim_viewer>)
                set_tests_properties(integration.viewer_cooked_offline integration.viewer_lobby
                    PROPERTIES TIMEOUT 45 RUN_SERIAL TRUE)
            endif()
        endif()
    endif()
    # 全栈用例还需要平台服务。脚本从 platform/bin 读取平台服务程序，它由平台的 Go 构建流程生成。此处只安排相关 C++ 目标的构建顺序。
    if(WIN32 AND Python3_Interpreter_FOUND)
        add_executable(fullstack_client_check tests/fullstack_client_check.cpp)
        target_link_libraries(fullstack_client_check PRIVATE bf_room_control net_transport)
        add_dependencies(fullstack_client_check bf_core bf_dedi_svr)
        sim_copy_mingw_runtime(fullstack_client_check)
        add_test(NAME integration.e2e_fullstack COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/run_fullstack.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/platform/bin/platform_srv.exe"
            $<TARGET_FILE:bf_dedi_svr> $<TARGET_FILE:fullstack_client_check> $<TARGET_FILE:bf_core>)
        set_tests_properties(integration.e2e_fullstack PROPERTIES TIMEOUT 100 RUN_SERIAL TRUE)
    endif()
    # 下面按命令行参数让同一个 headless_bots 程序进入不同的验收入口，例如重放、预测和远端插值。可以用 ctest --test-dir build -R gate.prediction 单独运行预测检查。
    add_test(NAME gate.tactical_gameplay COMMAND headless_bots --tactical-gameplay-check)
    add_test(NAME integration.net64 COMMAND headless_bots --net-64p-check)
    set_tests_properties(integration.net64 PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)
    add_test(NAME gate.flat_replay COMMAND headless_bots --fast)
    add_test(NAME gate.prediction COMMAND headless_bots --prediction-check)
    add_test(NAME gate.slots_interpolation COMMAND headless_bots --slots-interp-check)
    add_test(NAME gate.ballistics_rewind COMMAND headless_bots --ballistics-rewind-check)
    add_test(NAME gate.destruction_ffi COMMAND headless_bots --destruction-ffi-check)
    # 文档防腐败门禁：检查死链、孤儿文档、ABI/路由/内容漂移与中文注释基线，确保文档与源码同步。
    if(Python3_Interpreter_FOUND)
        add_test(NAME docs.freshness COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_docs.py")
    endif()
endif()
