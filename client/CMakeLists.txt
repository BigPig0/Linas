cmake_minimum_required(VERSION 3.20)
project(LinasClient CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

option(CLIENT_BUILD_APP "构建 xamlui 主控端（需要 xamlui 的构建产物）" ON)
# xamlui 是工作区内的独立项目（不随本仓提交）：默认取工作区 ../ui/xamlui，
# 可用 -DCLIENT_XAMLUI_DIR=... 或把 xamlui 安装到 $HOME/install 后指向安装前缀。
set(CLIENT_XAMLUI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../ui/xamlui" CACHE PATH
    "xamlui 仓库路径")
set(CLIENT_XAMLUI_LIBDIR "${CLIENT_XAMLUI_DIR}/build/lib/Debug" CACHE PATH
    "xamlui 预构建库目录（libxamlui.so 等）")

add_subdirectory(core)
add_subdirectory(host)
add_subdirectory(tools)

if(CLIENT_BUILD_APP)
    add_subdirectory(app)
endif()
