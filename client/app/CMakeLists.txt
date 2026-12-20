# 主控端（xamlui 应用壳 + 模块页面）
#
# 优先使用安装前缀导出的 xamlui CMake 包（跨平台、包含头文件/编译选项）；
# 找不到时退回旧模式：从 CLIENT_XAMLUI_DIR 源码 + CLIENT_XAMLUI_LIBDIR 预构建库引用。

find_package(xamlui CONFIG QUIET
    PATHS ${CMAKE_INSTALL_PREFIX}/lib/cmake/xamlui
    NO_DEFAULT_PATH)

if(xamlui_FOUND AND TARGET xamlui)
    message(STATUS "linas-client: 使用安装前缀的 xamlui（${xamlui_DIR}）")
    add_executable(linas-client main.cpp pages.cpp player.cpp ffplayer.cpp)
    target_link_libraries(linas-client PRIVATE xamlui rdcore)
    if(WIN32)
        # 部署时连同 xamlui.dll 一起放到 bin/（免手工复制运行库）
        install(FILES $<TARGET_FILE:xamlui> DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
else()
    find_library(XAMLUI_LIB NAMES xamlui
        PATHS ${CLIENT_XAMLUI_LIBDIR}
        NO_DEFAULT_PATH)
    if(NOT XAMLUI_LIB)
        message(WARNING "linas-client: 未找到 xamlui（安装前缀或 ${CLIENT_XAMLUI_LIBDIR}），跳过主控端构建")
        return()
    endif()
    message(STATUS "linas-client: xamlui ${XAMLUI_LIB}")

    add_executable(linas-client main.cpp pages.cpp player.cpp ffplayer.cpp)
    target_include_directories(linas-client PRIVATE ${CLIENT_XAMLUI_DIR}/src)
    target_link_libraries(linas-client PRIVATE ${XAMLUI_LIB} rdcore)
    if(NOT WIN32)
        # 运行期定位 libxamlui.so / libcairo.so 等同目录依赖
        set_target_properties(linas-client PROPERTIES
            BUILD_RPATH "${CLIENT_XAMLUI_LIBDIR}"
            INSTALL_RPATH "${CLIENT_XAMLUI_LIBDIR}")
    endif()
endif()

if(WIN32)
    target_compile_definitions(linas-client PRIVATE XAMLUI_WPF_COMPAT=1)
    # GUI 子系统：双击启动不弹命令行窗口；入口仍用 main()（自定义 entry）
    set_target_properties(linas-client PROPERTIES WIN32_EXECUTABLE TRUE)
    target_link_options(linas-client PRIVATE "/ENTRY:mainCRTStartup")
    # 客户端 FFmpeg 解码（安装在共享前缀）；WASAPI/COM + GDI AlphaBlend
    find_path(FFMPEG_INCLUDE_DIR libavformat/avformat.h
        PATHS ${CMAKE_INSTALL_PREFIX}/include NO_DEFAULT_PATH)
    find_library(FFMPEG_AVFORMAT_LIB avformat
        PATHS ${CMAKE_INSTALL_PREFIX}/lib NO_DEFAULT_PATH)
    find_library(FFMPEG_AVCODEC_LIB avcodec
        PATHS ${CMAKE_INSTALL_PREFIX}/lib NO_DEFAULT_PATH)
    find_library(FFMPEG_AVUTIL_LIB avutil
        PATHS ${CMAKE_INSTALL_PREFIX}/lib NO_DEFAULT_PATH)
    find_library(FFMPEG_SWSCALE_LIB swscale
        PATHS ${CMAKE_INSTALL_PREFIX}/lib NO_DEFAULT_PATH)
    find_library(FFMPEG_SWRESAMPLE_LIB swresample
        PATHS ${CMAKE_INSTALL_PREFIX}/lib NO_DEFAULT_PATH)
    if(NOT FFMPEG_INCLUDE_DIR OR NOT FFMPEG_AVFORMAT_LIB OR NOT FFMPEG_AVCODEC_LIB
       OR NOT FFMPEG_AVUTIL_LIB OR NOT FFMPEG_SWSCALE_LIB OR NOT FFMPEG_SWRESAMPLE_LIB)
        message(FATAL_ERROR "linas-client: 未找到 FFmpeg（需要安装前缀的 libav* 头文件与库）")
    endif()
    target_include_directories(linas-client PRIVATE ${FFMPEG_INCLUDE_DIR})
    target_link_libraries(linas-client PRIVATE
        ${FFMPEG_AVFORMAT_LIB} ${FFMPEG_AVCODEC_LIB} ${FFMPEG_AVUTIL_LIB}
        ${FFMPEG_SWSCALE_LIB} ${FFMPEG_SWRESAMPLE_LIB} ole32 msimg32 d3d11 dxgi)
    # 运行库（DLL）随客户端一起部署
    file(GLOB FFMPEG_DLLS "${CMAKE_INSTALL_PREFIX}/bin/avcodec-*.dll"
         "${CMAKE_INSTALL_PREFIX}/bin/avformat-*.dll"
         "${CMAKE_INSTALL_PREFIX}/bin/avutil-*.dll"
         "${CMAKE_INSTALL_PREFIX}/bin/swscale-*.dll"
         "${CMAKE_INSTALL_PREFIX}/bin/swresample-*.dll")
    if(FFMPEG_DLLS)
        install(FILES ${FFMPEG_DLLS} DESTINATION ${CMAKE_INSTALL_BINDIR})
    endif()
endif()

install(TARGETS linas-client RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
