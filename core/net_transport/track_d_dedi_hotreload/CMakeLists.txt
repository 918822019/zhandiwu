cmake_minimum_required(VERSION 3.20)
project(TrackDediHotReload LANGUAGES C CXX)

include(CTest)
# 此目录含两类独立功能：专服的固定步调度器，以及客户端动态库的热重载。下方测试会用简化的动态库替换真实核心来验证状态恢复。
find_package(Threads REQUIRED)
if(MSVC)
    add_compile_options(/utf-8)
endif()

if(NOT BF_TRACK_LIBRARY_TYPE)
    set(BF_TRACK_LIBRARY_TYPE STATIC)
endif()
add_library(track_d_dedi_hotreload ${BF_TRACK_LIBRARY_TYPE}
    dedi_tick_scheduler.cpp
    core_dll_hot_reloader.cpp)
target_compile_features(track_d_dedi_hotreload PUBLIC cxx_std_20)
set_target_properties(track_d_dedi_hotreload PROPERTIES CXX_EXTENSIONS OFF)
target_include_directories(track_d_dedi_hotreload
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../include")
target_link_libraries(track_d_dedi_hotreload PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
if(WIN32)
    target_link_libraries(track_d_dedi_hotreload PRIVATE winmm)
endif()

if(BUILD_TESTING)
    # 同一份 C 源码分别编译成两个测试 DLL，宏中的版本标识分别为 1、2。加载器可以验证替换后实际运行的是哪一个版本。
    function(add_mock_core target build_id)
        add_library(${target} SHARED mock_bf_core_dll.c)
        target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
        target_compile_definitions(${target} PRIVATE MOCK_CORE_BUILD_ID=${build_id})
        set_target_properties(${target} PROPERTIES
            C_STANDARD 99 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
            WINDOWS_EXPORT_ALL_SYMBOLS ON)
        if(MSVC)
            target_compile_options(${target} PRIVATE /Z7)
            target_link_options(${target} PRIVATE /DEBUG:FULL /INCREMENTAL:NO)
        else()
            target_compile_options(${target} PRIVATE -Wall -Wextra -pedantic-errors)
        endif()
    endfunction()

    add_mock_core(mock_bf_core_dll 1)
    add_mock_core(mock_bf_core_dll_v2 2)

    add_executable(test_track_d test_track_d.cpp)
    set_target_properties(test_track_d PROPERTIES CXX_EXTENSIONS OFF)
    target_link_libraries(test_track_d PRIVATE track_d_dedi_hotreload Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(test_track_d mock_bf_core_dll mock_bf_core_dll_v2)
    # 总工程还要核对真实动态库的全部入口，并用只读装备包检查重载。
    # 单独构建本目录时没有完整模拟核心，仍可运行原有两版简化库的测试。
    if(TARGET sim_core)
        add_dependencies(test_track_d bf_core)
        target_compile_definitions(test_track_d PRIVATE
            TRACK_D_REAL_CORE="$<TARGET_FILE:bf_core>"
            TRACK_D_WEAPONS="${CMAKE_CURRENT_SOURCE_DIR}/../../../cooked_sim_data/weapons.simwep")
    endif()

    if(MSVC)
        target_compile_definitions(test_track_d PRIVATE
            TRACK_D_PDB_V1="$<TARGET_PDB_FILE:mock_bf_core_dll>"
            TRACK_D_PDB_V2="$<TARGET_PDB_FILE:mock_bf_core_dll_v2>")
    endif()
    # 热重载测试需要可写目录放置临时副本。环境变量未指定时，使用当前构建目录。
    set(TRACK_D_TEST_SCRATCH_DIR "${CMAKE_CURRENT_BINARY_DIR}" CACHE PATH
        "Existing writable directory for the timed hot-reload transaction")
    # 直接运行 test_track_d 时也使用本次构建的两份库。由 CMake 算出路径，
    # 无需在测试中猜测平台前缀、扩展名或多配置生成器的输出目录。
    target_compile_definitions(test_track_d PRIVATE
        TRACK_D_DEFAULT_SCRATCH_DIR="${TRACK_D_TEST_SCRATCH_DIR}"
        TRACK_D_MOCK_V1="$<TARGET_FILE:mock_bf_core_dll>"
        TRACK_D_MOCK_V2="$<TARGET_FILE:mock_bf_core_dll_v2>")
    # 与直接运行共用同一个入口。显式传目录会导致测试程序忽略 TRACK_D_TEST_SCRATCH_DIR 环境变量。
    add_test(NAME track_d COMMAND test_track_d)
    set_tests_properties(track_d PROPERTIES TIMEOUT 20)
endif()
