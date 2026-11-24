# 无头验收工具
add_executable(relay-smoke relay_smoke.cpp)
target_link_libraries(relay-smoke PRIVATE rdcore)

# §5 编解码协商纯函数验证（轻量 assert）
add_executable(codec-nego-test codec_nego_test.cpp)
target_link_libraries(codec-nego-test PRIVATE rdcore)
