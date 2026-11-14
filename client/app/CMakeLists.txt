# 主控端（xamlui 应用壳 + 模块页面）
find_library(XAMLUI_LIB NAMES xamlui
    PATHS ${CLIENT_XAMLUI_LIBDIR}
    NO_DEFAULT_PATH)
if(NOT XAMLUI_LIB)
    message(WARNING "linas-client: 未找到 libxamlui（${CLIENT_XAMLUI_LIBDIR}），跳过主控端构建")
    return()
endif()
message(STATUS "linas-client: xamlui ${XAMLUI_LIB}")

add_executable(linas-client
    main.cpp
    pages.cpp)
target_include_directories(linas-client PRIVATE ${CLIENT_XAMLUI_DIR}/src)
target_link_libraries(linas-client PRIVATE ${XAMLUI_LIB} rdcore)
# 运行期定位 libxamlui.so / libcairo.so 等同目录依赖
set_target_properties(linas-client PROPERTIES
    BUILD_RPATH "${CLIENT_XAMLUI_LIBDIR}"
    INSTALL_RPATH "${CLIENT_XAMLUI_LIBDIR}")
