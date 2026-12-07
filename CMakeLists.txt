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

# 是否启用媒体缩略图（依赖 ffmpeg，会因静态链接显著增大可执行文件）
option(LINAS_WITH_THUMBNAILS "启用媒体缩略图（需要 ffmpeg）" ON)
# 是否剥离发布版可执行文件的符号表（GCC/Clang，可大幅减小体积）
option(LINAS_STRIP "剥离发布版可执行文件符号表" ON)

if(WIN32)
    add_definitions(-D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DWINDOWS_IMPL)
    add_compile_options(/utf-8)
    # libmariadb 静态库内置 zlib，与独立 zlib 存在同名符号（与 RelayLive 同样的处理）
    add_link_options(/FORCE:MULTIPLE)
    # Windows 兼容层：POSIX 时间/字符串函数 + <unistd.h> 替身
    add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:/FI${CMAKE_CURRENT_SOURCE_DIR}/src/core/win_compat.h>")
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/src/core/win)
    # ---- 活动代码页声明为 UTF-8 ----
    # MSVC 的 std::filesystem::path / CRT 窄接口按进程 ACP 解析窄字符串；中文系统
    # ACP=936(GBK)，UTF-8 路径（如 "子目录"）转换失败会抛 filesystem_error 并终止
    # 进程。嵌入该清单后 ACP 变为 65001，全进程窄字符串统一按 UTF-8 处理。
    set(LINAS_UTF8_MANIFEST ${CMAKE_BINARY_DIR}/linas-utf8.manifest)
    file(WRITE ${LINAS_UTF8_MANIFEST}
"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>
<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">
  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">
    <windowsSettings>
      <activeCodePage xmlns=\"http://schemas.microsoft.com/SMI/2019/WindowsSettings\">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
")
    add_link_options("/MANIFEST:EMBED" "/MANIFESTINPUT:${LINAS_UTF8_MANIFEST}")
else()
    add_compile_options(-Wall -finput-charset=utf-8 -fexec-charset=utf-8)
    # 函数/数据分节 + 回收未用节，减小体积
    add_compile_options(-ffunction-sections -fdata-sections)
    add_link_options(-Wl,--gc-sections)
    if(LINAS_STRIP AND CMAKE_BUILD_TYPE STREQUAL "Release")
        add_link_options(-s)
    endif()
endif()

# ---- 依赖查找 ----
include(GNUInstallDirs)
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(LinasDeps)

# ---- 选项目录 ----
option(LINAS_BUILD_APPS "构建 Linas 可执行程序" ON)
option(LINAS_BUILD_DEV_APPS "构建单功能调试程序（linas-media/storage/rdesk；默认不安装）" OFF)
option(LINAS_BUILD_TESTS "构建 Linas 测试（单元 + 端到端冒烟）" ON)
option(LINAS_COVERAGE "启用 gcov 覆盖率统计（Debug/-O0，仅用于 scripts/coverage.sh）" OFF)

if(LINAS_COVERAGE)
    message(STATUS "Linas: 覆盖率构建（-O0 -g --coverage）")
    add_compile_options(-O0 -g --coverage -fno-inline)
    add_link_options(--coverage)
endif()

if(LINAS_BUILD_TESTS)
    # enable_testing 必须在 add_subdirectory(src) 之前，否则 src 内各库注册的
    # add_test（如 rdesk 的 golden/ws 测试）不会进入 ctest 清单。
    enable_testing()
endif()

add_subdirectory(src)
if(LINAS_BUILD_APPS)
    add_subdirectory(apps)
endif()

if(LINAS_BUILD_TESTS)
    add_subdirectory(tests)
endif()

# ---- 安装规则 ----
# 头文件（供二次开发；运行部署可忽略）
install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/src/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/linas
    FILES_MATCHING PATTERN "*.h")
# 配置与前端资源
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/conf/linas.conf
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/linas)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/conf/uvlogplus.properties
    DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/linas)
# 注意：**不打包** SSH 主机私钥与用户的 authorized_keys ——
#   * 主机密钥由程序首次启动时用 ssh-keygen 生成（见 CShareManager）；
#   * authorized_keys 属于运行期数据，由管理员自行放入 conf/authorized_keys.d/。
# 这里只保证目录存在（空目录），避免运行期因缺目录报错。
install(DIRECTORY DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/linas/authorized_keys.d)

# rdesk-web 网页客户端：install 阶段先对源码树 www/rdesk-web 执行补丁脚本
# （幂等，含 .gz 重建），再随 www/ 一起安装 —— 免去手工跑 patch-web.py。
# 源码树缺引擎文件（如干净克隆）时仅提示跳过，不阻塞安装。
find_program(LINAS_PYTHON3 python3)
if(LINAS_PYTHON3)
    install(CODE "
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/www/rdesk-web/js/dist/index.js)
    execute_process(
        COMMAND ${LINAS_PYTHON3} ${CMAKE_CURRENT_SOURCE_DIR}/packaging/rdesk-web/patch-web.py
                ${CMAKE_CURRENT_SOURCE_DIR}/www/rdesk-web
        RESULT_VARIABLE _rdesk_patch_ret
        OUTPUT_VARIABLE _rdesk_patch_out ERROR_VARIABLE _rdesk_patch_out
        OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT _rdesk_patch_ret EQUAL 0)
        message(WARNING \"rdesk-web 补丁失败（ret=\${_rdesk_patch_ret}），继续安装未打补丁版本:\\n\${_rdesk_patch_out}\")
    else()
        message(STATUS \"rdesk-web 补丁完成\")
    endif()
else()
    message(STATUS \"www/rdesk-web 引擎文件不存在，跳过 rdesk-web 补丁\")
endif()")
else()
    message(WARNING "未找到 python3，rdesk-web 网页补丁需手工执行 packaging/rdesk-web/patch-web.py")
endif()

install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/www/
    DESTINATION ${CMAKE_INSTALL_DATADIR}/linas/www)
# 文档
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/doc/design.md
              ${CMAKE_CURRENT_SOURCE_DIR}/doc/api.md
              ${CMAKE_CURRENT_SOURCE_DIR}/doc/privd.md
              ${CMAKE_CURRENT_SOURCE_DIR}/doc/testing.md
              ${CMAKE_CURRENT_SOURCE_DIR}/doc/install.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR})
# systemd 单元（模板：安装脚本会替换前缀）
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/packaging/systemd/linas-web.service
              ${CMAKE_CURRENT_SOURCE_DIR}/packaging/systemd/linas-share.service
              ${CMAKE_CURRENT_SOURCE_DIR}/packaging/systemd/linas-privd.service
    DESTINATION ${CMAKE_INSTALL_DATADIR}/linas/systemd)
