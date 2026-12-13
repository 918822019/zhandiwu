cmake_minimum_required(VERSION 3.20)
project(bf_asset_baker LANGUAGES CXX)
if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8)
endif()

# 烘焙器可以单独编译。这里只引入格式头文件，不需要链接模拟核心或物理引擎。
set(REPO "${CMAKE_CURRENT_SOURCE_DIR}/../..")
add_library(bf_baker_core STATIC
    baker_math_convert.cpp building_support_solver.cpp binary_writer.cpp
    simmap_writer.cpp simanim_writer.cpp mini_json.cpp content_packer.cpp)
target_include_directories(bf_baker_core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${REPO}/shared/include")
if(MSVC)
    target_compile_options(bf_baker_core PRIVATE /W4 /permissive- /fp:precise)
else()
    target_compile_options(bf_baker_core PRIVATE -Wall -Wextra -Wpedantic -ffp-contract=off)
endif()
add_executable(bf_asset_baker bf_asset_baker_cli.cpp)
target_link_libraries(bf_asset_baker PRIVATE bf_baker_core)
add_executable(test_asset_baker test_asset_baker.cpp)
target_link_libraries(test_asset_baker PRIVATE bf_baker_core)
# 旧场景和仓库成品只读。测试把旧资产写到构建目录，逐字节确认它们与仓库样本相同。
set(SCENE "${CMAKE_CURRENT_SOURCE_DIR}/assets/rotterdam_greybox.scene")
set(COOKED "${REPO}/cooked_sim_data")
target_compile_definitions(test_asset_baker PRIVATE BF_DEFAULT_SCENE="${SCENE}" BF_DEFAULT_OUTPUT="${COOKED}")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
enable_testing()
add_test(NAME baker.unit_and_generate COMMAND test_asset_baker "${SCENE}" "${COOKED}")
add_test(NAME baker.independent_validation COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/validate_cooked_assets.py" "${COOKED}")
# 测试依赖前一步生成的资源。CTest 的 fixture 把生成步骤登记为前置条件，再执行后面的校验。
set_tests_properties(baker.unit_and_generate PROPERTIES FIXTURES_SETUP baked)
set_tests_properties(baker.independent_validation PROPERTIES FIXTURES_REQUIRED baked)
# 只有兼容性测试需要编译核心里的解码器，用它们直接读取烘焙结果。
# 小型 JSON 读取器只负责查清单。二进制解码直接使用下方三个核心源文件。
add_executable(test_core_asset_compat test_core_asset_compat.cpp mini_json.cpp
    "${REPO}/core/src/assets/sim_map.cpp" "${REPO}/core/src/assets/weapon_catalog.cpp"
    "${REPO}/core/src/assets/sim_anim_library.cpp")
target_include_directories(test_core_asset_compat PRIVATE
    "${REPO}/core/include" "${REPO}/core/src/assets" "${REPO}/shared/include")
# 这三个程序只用标准库和仓库源码，无需在链接后扫描、复制 vcpkg 的 DLL。
# 只设置本工程的目标，避免用户全局安装的 vcpkg 在这里额外启动 PowerShell。
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    set_target_properties(bf_asset_baker test_asset_baker test_core_asset_compat
        PROPERTIES VS_GLOBAL_VcpkgApplocalDeps "false")
endif()
add_test(NAME baker.actual_core_decoders COMMAND test_core_asset_compat "${COOKED}")
set_tests_properties(baker.actual_core_decoders PROPERTIES FIXTURES_REQUIRED baked)
# 先由原有单元测试在构建目录生成四份旧文件，再在同一目录里增量生成新版资产。仓库目录始终只读。
set(CONTENT "${REPO}/content")
set(TEST_OUTPUT "$<TARGET_FILE_DIR:test_asset_baker>/baker_test_output")
add_test(NAME baker.content_bake COMMAND bf_asset_baker --content "${CONTENT}" --out "${TEST_OUTPUT}")
set_tests_properties(baker.content_bake PROPERTIES FIXTURES_REQUIRED baked FIXTURES_SETUP mixed)
add_test(NAME baker.content_validation COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/validate_cooked_assets.py" "${TEST_OUTPUT}")
set_tests_properties(baker.content_validation PROPERTIES FIXTURES_REQUIRED mixed)
# 仓库里的成品尚未更新时，也让核心实际读取这次刚烘焙的所有地图和新增记录。
add_test(NAME baker.content_core_decoders COMMAND test_core_asset_compat "${TEST_OUTPUT}")
set_tests_properties(baker.content_core_decoders PROPERTIES FIXTURES_REQUIRED mixed)
# 反向用例在临时副本上故意破坏数据，检查校验器是否按预期拒绝。这使正常产物仍可用于其他测试。
add_test(NAME baker.validator_negative_cases COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/test_validate_cooked_assets.py" "${TEST_OUTPUT}" "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(baker.validator_negative_cases PROPERTIES FIXTURES_REQUIRED mixed)
# 另起空目录连续打包，覆盖没有旧资产的情况。错误输入也只改测试专用的源文件副本。
foreach(case IN ITEMS determinism invalid_sources extensions options)
    add_test(NAME baker.content_${case} COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/test_content_baker.py" "${case}" "$<TARGET_FILE:bf_asset_baker>"
        "${CONTENT}" "${CMAKE_CURRENT_BINARY_DIR}")
endforeach()
