# 特权助手：客户端（web 侧，普通用户）与服务端（linas-privd，root）分开成两个库，
# 避免普通业务进程链接到 fork/exec 的特权执行代码。
add_library(linas_priv STATIC
    priv_client.cpp)

target_include_directories(linas_priv PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_priv PUBLIC linas_core)

add_library(linas_privd STATIC
    priv_server.cpp)

target_include_directories(linas_privd PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_privd PUBLIC linas_core)
