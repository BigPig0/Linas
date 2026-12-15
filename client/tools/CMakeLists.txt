# 无头验收工具
add_executable(relay-smoke relay_smoke.cpp)
target_link_libraries(relay-smoke PRIVATE rdcore)

# §5 编解码协商纯函数验证（轻量 assert）
add_executable(codec-nego-test codec_nego_test.cpp)
target_link_libraries(codec-nego-test PRIVATE rdcore)

# 客户端核心 API 冒烟（登录/文件/共享/回收站/上传下载进度，无 GUI）
add_executable(api-smoke api_smoke.cpp)
target_link_libraries(api-smoke PRIVATE rdcore)

# 远控协议补充（显示/剪贴板/zstd/音频帧）纯函数验证
add_executable(rdesk-proto-test rdesk_proto_test.cpp)
target_link_libraries(rdesk-proto-test PRIVATE rdcore)
