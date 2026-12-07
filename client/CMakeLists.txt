cmake_minimum_required(VERSION 3.20)
project(LinasClient CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

include(GNUInstallDirs)

if(MSVC)
    add_compile_options(/utf-8)
    # 与工作区其它库保持一致：Release 使用动态 CRT（/MD）
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    # ---- 活动代码页声明为 UTF-8 ----
    # 中文系统 ACP=936 时，std::filesystem::path 等窄字符串按 GBK 解析，UTF-8
    # 路径（"子目录"）会转换失败抛异常。嵌入清单后 ACP=65001，全进程按 UTF-8。
    set(CLIENT_UTF8_MANIFEST ${CMAKE_BINARY_DIR}/linas-client-utf8.manifest)
    file(WRITE ${CLIENT_UTF8_MANIFEST}
"<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>
<assembly xmlns=\"urn:schemas-microsoft-com:asm.v1\" manifestVersion=\"1.0\">
  <application xmlns=\"urn:schemas-microsoft-com:asm.v3\">
    <windowsSettings>
      <activeCodePage xmlns=\"http://schemas.microsoft.com/SMI/2019/WindowsSettings\">UTF-8</activeCodePage>
    </windowsSettings>
  </application>
</assembly>
")
    add_link_options("/MANIFEST:EMBED" "/MANIFESTINPUT:${CLIENT_UTF8_MANIFEST}")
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

install(TARGETS linas-host RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

if(CLIENT_BUILD_APP)
    add_subdirectory(app)
endif()
