cmake_minimum_required(VERSION 3.16)
project(Linas LANGUAGES C CXX)

# ============================================================================
# Linas —— NAS 系统功能合集
#   * 只包含 Linas 自身的应用层代码；
#   * 全部外部依赖（自研基础库 + 第三方库）统一从安装前缀查找，
#     默认前缀由 -DCMAKE_INSTALL_PREFIX=... 指定（工作区约定为 $HOME/install）。
#   * 产物为多个独立可执行程序（见 apps/）。
# ============================================================================

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

if(WIN32)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -DWIN32_LEAN_AND_MEAN)
    add_compile_options(/utf-8)
else()
    add_compile_options(-Wall -finput-charset=utf-8 -fexec-charset=utf-8)
endif()

# ---- 依赖查找 ----
include(GNUInstallDirs)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(LinasDeps)

# ---- 选项目录 ----
option(LINAS_BUILD_APPS "构建 Linas 可执行程序" ON)

add_subdirectory(src)
if(LINAS_BUILD_APPS)
    add_subdirectory(apps)
endif()

# ---- 安装规则（可选） ----
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/src/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/linas
    FILES_MATCHING PATTERN "*.h")
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/conf/linas.conf
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/linas)
