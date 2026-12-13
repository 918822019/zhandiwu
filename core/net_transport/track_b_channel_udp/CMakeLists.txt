cmake_minimum_required(VERSION 3.20)
project(track_b_channel_udp LANGUAGES CXX)

# 这个子工程用同一套握手和通道逻辑驱动真实 UDP 与内存回环后端，便于比较实际收发和可重复的弱网测试。
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
endif()

if(NOT BF_TRACK_LIBRARY_TYPE)
    set(BF_TRACK_LIBRARY_TYPE STATIC)
endif()
add_library(track_b_channel_udp ${BF_TRACK_LIBRARY_TYPE}
    dual_channel_session.cpp
    transport_detail.cpp
    weaknet_loopback_backend.cpp
    native_udp_backend.cpp
)
target_include_directories(track_b_channel_udp PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}/../include")
# 真实 UDP 后端在 Windows 调用 Winsock，因此链接 ws2_32。弱网回环后端与它一起编译，测试可按场景选用。
if(WIN32)
    target_link_libraries(track_b_channel_udp PRIVATE ws2_32)
endif()

add_executable(test_track_b test_track_b.cpp)
# 线程依赖属于验收程序。在不同平台上由 CMake 的 Threads::Threads 选择所需的标志或系统库。
find_package(Threads REQUIRED)
target_link_libraries(test_track_b PRIVATE track_b_channel_udp Threads::Threads)
foreach(target IN ITEMS track_b_channel_udp test_track_b)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /fp:precise /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endforeach()

enable_testing()
add_test(NAME track_b_acceptance COMMAND test_track_b)
