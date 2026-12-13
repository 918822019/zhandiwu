# The four directories can also be configured as independent acceptance projects.
# In the assembled build their object files live in the shipped archive itself.
# 四个子目录分别实现编码、UDP 双通道、GNS 适配、服务器调度和热重载（后两项在 D 中）。在总工程里，它们先生成目标文件，再一起进入 net_transport 静态库。
set(BF_TRACK_LIBRARY_TYPE OBJECT)
add_subdirectory(track_a_codec)
add_subdirectory(track_b_channel_udp)
add_subdirectory(track_c_gns)
add_subdirectory(track_d_dedi_hotreload)

add_library(net_transport STATIC game_session.cpp udp_client_link.cpp)
# 将会话和 UDP 客户端与四个子模块组合。PUBLIC 还把使用子模块所需的编译条件传给链接 net_transport 的服务器、客户端与测试。
target_link_libraries(net_transport PUBLIC track_a_codec track_b_channel_udp track_c_gns track_d_dedi_hotreload)
target_include_directories(net_transport PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../include" "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(net_transport PUBLIC cxx_std_20)
sim_apply_deterministic_fp(net_transport)

# 这个测试链接完整网络库来检查会话行为，和各子目录分别注册的模块测试互补。
if(BUILD_TESTING)
    add_executable(test_game_session test_game_session.cpp)
    target_link_libraries(test_game_session PRIVATE net_transport sim_core)
    # 会话集成测试用真实地图核对小队换人后的战绩。测试只读烘焙文件。
    target_include_directories(test_game_session PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../apps")
    target_compile_definitions(test_game_session PRIVATE
        SESSION_TEST_MAP="${CMAKE_CURRENT_SOURCE_DIR}/../../cooked_sim_data/maps/proving_ground.simmap")
    add_test(NAME session.integration COMMAND test_game_session)
endif()
