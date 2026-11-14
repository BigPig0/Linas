# 无头验收工具
add_executable(relay-smoke relay_smoke.cpp)
target_link_libraries(relay-smoke PRIVATE rdcore)
