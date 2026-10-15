# ============================================================================
# LinasDeps.cmake —— Linas 外部依赖查找
#
# 约定（见工作区 AGENTS.md）：
#   * 所有依赖都已编译安装到统一的安装前缀（默认 $HOME/install）；
#   * Linas 只从该前缀查找依赖，不引用任何其它项目的源码路径；
#   * 前缀通过 -DCMAKE_INSTALL_PREFIX=... 传入，也可用 -DLINAS_DEP_PREFIX=... 单独覆盖。
#
# 查找结果：
#   * 目标 linas_platform —— 公共头文件目录 + 常用库（UV/日志/网络/工具/加密/序列化/TLS）
#   * 目标 linas_database —— ludb + sqlite 后端（后端需要整档链接）
# ============================================================================

if(DEFINED LINAS_DEP_PREFIX AND NOT LINAS_DEP_PREFIX STREQUAL "")
    set(_linas_prefix "${LINAS_DEP_PREFIX}")
else()
    set(_linas_prefix "${CMAKE_INSTALL_PREFIX}")
endif()

if(_linas_prefix STREQUAL "" OR _linas_prefix STREQUAL "/usr/local")
    message(WARNING
        "Linas: 依赖前缀为 '${_linas_prefix}'。请使用 "
        "-DCMAKE_INSTALL_PREFIX=$HOME/install 指定依赖安装前缀。")
endif()
message(STATUS "Linas dependency prefix: ${_linas_prefix}")

# ---- 查找辅助 ----
macro(linas_require_path _var _header _subdir)
    find_path(${_var} NAMES ${_header}
        PATHS "${_linas_prefix}/include/${_subdir}" NO_DEFAULT_PATH)
    if(NOT ${_var})
        message(FATAL_ERROR "Linas: 未找到头文件 ${_header}（查找于 ${_linas_prefix}/include/${_subdir}）")
    endif()
endmacro()

macro(linas_require_lib _var _names)
    find_library(${_var} NAMES ${_names}
        PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
    if(NOT ${_var})
        message(FATAL_ERROR "Linas: 未找到库 ${_names}（查找于 ${_linas_prefix}/lib）")
    endif()
endmacro()

# ---- 头文件 ----
linas_require_path(LINAS_UV_INC            uv.h          "")
linas_require_path(LINAS_UVLOGPLUS_INC     uvlogplus.h   "uvlogplus")
linas_require_path(LINAS_UVNETPLUS_INC     uvnetplus.h   "uvnetplus")
linas_require_path(LINAS_UTIL_INC          util.h        "util")
linas_require_path(LINAS_UTILC_INC         utilc.h       "utilc")
linas_require_path(LINAS_CRYPTO_INC        sha1.h        "crypto")
linas_require_path(LINAS_LUDB_INC          ludb.h        "ludb")
linas_require_path(LINAS_CJSON_INC         cJSON.h       "cjson")
linas_require_path(LINAS_SQLITE3_INC       sqlite3.h     "")
linas_require_path(LINAS_PUGIXML_INC       pugixml.hpp   "")
linas_require_path(LINAS_ZLIB_INC          zlib.h        "")
linas_require_path(LINAS_MBEDTLS_INC       mbedtls/ssl.h "")

# ---- 库文件 ----
linas_require_lib(LINAS_UV_LIB          "uv;libuv")
linas_require_lib(LINAS_UVLOGPLUS_LIB   "uvlogplus")
linas_require_lib(LINAS_UVNETPLUS_LIB   "uvnetplus")
linas_require_lib(LINAS_UTIL_LIB        "util")
linas_require_lib(LINAS_UTILC_LIB       "utilc")
linas_require_lib(LINAS_CRYPTO_LIB      "minicrypto;crypto")
linas_require_lib(LINAS_LUDB_LIB        "ludb")
linas_require_lib(LINAS_LUDB_SQLITE_LIB "ludb_sqlite")
linas_require_lib(LINAS_LUA_LIB         "lua")
linas_require_lib(LINAS_CJSON_LIB       "cjson")
linas_require_lib(LINAS_SQLITE3_LIB     "sqlite3")
linas_require_lib(LINAS_PUGIXML_LIB     "pugixml")
linas_require_lib(LINAS_ZLIB_LIB        "z;zlib")
linas_require_lib(LINAS_MBEDTLS_LIB     "mbedtls")
linas_require_lib(LINAS_MBEDX509_LIB    "mbedx509")
linas_require_lib(LINAS_MBEDCRYPTO_LIB  "mbedcrypto")

# uvnetplus 在构建时开启了 redis/amqp/sip，其静态库会引用这些协议库
linas_require_lib(LINAS_HIREDIS_LIB     "hiredis")
linas_require_lib(LINAS_AMQP_LIB        "rabbitmq")
linas_require_lib(LINAS_OSIP_LIB        "osip2")
linas_require_lib(LINAS_OSIPPARSER_LIB  "osipparser2")

# ---- ffmpeg（媒体缩略图，可选）----
find_path(LINAS_AV_INC NAMES libavformat/avformat.h PATHS "${_linas_prefix}/include" NO_DEFAULT_PATH)
find_library(LINAS_AVFORMAT_LIB NAMES avformat PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
find_library(LINAS_AVCODEC_LIB  NAMES avcodec  PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
find_library(LINAS_AVUTIL_LIB   NAMES avutil   PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
find_library(LINAS_SWSCALE_LIB  NAMES swscale  PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
find_library(LINAS_SWRESAMPLE_LIB NAMES swresample PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
find_library(LINAS_X264_LIB     NAMES x264     PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)

if(LINAS_AV_INC AND LINAS_AVFORMAT_LIB AND LINAS_AVCODEC_LIB AND LINAS_AVUTIL_LIB AND LINAS_SWSCALE_LIB)
    set(LINAS_HAS_FFMPEG ON)
    message(STATUS "Linas: ffmpeg found, 启用媒体缩略图")
else()
    set(LINAS_HAS_FFMPEG OFF)
    message(WARNING "Linas: 未找到 ffmpeg，媒体缩略图将被禁用")
endif()

# ---- 公共平台依赖 ----
# 注意：libuvnetplus.a 在 USE_TLS=ON 下编译，虚表包含 TLS 接口，
#       因此消费方必须一致地定义 USE_TLS。
add_library(linas_platform INTERFACE)
target_include_directories(linas_platform INTERFACE
    ${LINAS_UV_INC}
    ${LINAS_UVLOGPLUS_INC}
    ${LINAS_UVNETPLUS_INC}
    ${LINAS_UTIL_INC}
    ${LINAS_UTILC_INC}
    ${LINAS_CRYPTO_INC}
    ${LINAS_CJSON_INC}
    ${LINAS_SQLITE3_INC}
    ${LINAS_PUGIXML_INC}
    ${LINAS_ZLIB_INC}
    ${LINAS_MBEDTLS_INC})
target_compile_definitions(linas_platform INTERFACE USE_TLS)
target_link_libraries(linas_platform INTERFACE
    ${LINAS_UVNETPLUS_LIB}
    ${LINAS_UVLOGPLUS_LIB}
    ${LINAS_UTIL_LIB}
    ${LINAS_UTILC_LIB}
    ${LINAS_CRYPTO_LIB}
    ${LINAS_CJSON_LIB}
    ${LINAS_PUGIXML_LIB}
    ${LINAS_ZLIB_LIB}
    ${LINAS_MBEDTLS_LIB}
    ${LINAS_MBEDX509_LIB}
    ${LINAS_MBEDCRYPTO_LIB}
    ${LINAS_HIREDIS_LIB}
    ${LINAS_AMQP_LIB}
    ${LINAS_OSIP_LIB}
    ${LINAS_OSIPPARSER_LIB}
    ${LINAS_UV_LIB})
if(NOT WIN32)
    target_link_libraries(linas_platform INTERFACE pthread dl)
endif()

# ---- 数据库依赖 ----
# ludb 的各后端通过静态初始化自注册，sqlite 后端必须整档链接。
add_library(linas_database INTERFACE)
target_include_directories(linas_database INTERFACE ${LINAS_LUDB_INC} ${LINAS_SQLITE3_INC})
# 后端必须整档链接（否则自注册代码不会被取出）；
# 后端引用核心 ludb 的符号，因此核心库需排在后端之后。
if(MSVC)
    target_link_libraries(linas_database INTERFACE
        "/WHOLEARCHIVE:${LINAS_LUDB_SQLITE_LIB}"
        ${LINAS_LUDB_LIB}
        ${LINAS_SQLITE3_LIB}
        ${LINAS_LUA_LIB})
else()
    target_link_libraries(linas_database INTERFACE
        "-Wl,--whole-archive" ${LINAS_LUDB_SQLITE_LIB} "-Wl,--no-whole-archive"
        ${LINAS_LUDB_LIB}
        ${LINAS_SQLITE3_LIB}
        ${LINAS_LUA_LIB})
endif()
