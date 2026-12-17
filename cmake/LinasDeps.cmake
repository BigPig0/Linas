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
# RustDesk secure_tcp 需要 X25519 + XSalsa20-Poly1305（libsodium）
linas_require_path(LINAS_SODIUM_INC        sodium.h      "")

# ---- 库文件 ----
linas_require_lib(LINAS_UV_LIB          "uv;libuv")
linas_require_lib(LINAS_UVLOGPLUS_LIB   "uvlogplus")
linas_require_lib(LINAS_UVNETPLUS_LIB   "uvnetplus")
linas_require_lib(LINAS_UTIL_LIB        "util")
linas_require_lib(LINAS_UTILC_LIB       "utilc")
linas_require_lib(LINAS_CRYPTO_LIB      "minicrypto;crypto")
linas_require_lib(LINAS_LUDB_LIB        "ludb")
linas_require_lib(LINAS_LUDB_SQLITE_LIB "ludb_sqlite")
# L2：mysql 后端（可选；缺库时配置 backend=mysql 会明确报错）
linas_require_lib(LINAS_LUDB_MYSQL_LIB  "ludb_mysql")
linas_require_lib(LINAS_MARIADB_LIB     "mariadb;mariadbclient")
# libmariadb 的 TLS 依赖系统 OpenSSL（注意不要取到安装前缀里的自研 libcrypto）
# 系统可能只装了运行库（无 libssl.so 链接名），故按 soname 查找
find_file(LINAS_SYS_SSL_LIB    NAMES libssl.so.3 libssl.so.1.1
           PATHS /usr/lib/x86_64-linux-gnu /usr/lib NO_DEFAULT_PATH)
find_file(LINAS_SYS_CRYPTO_LIB NAMES libcrypto.so.3 libcrypto.so.1.1
           PATHS /usr/lib/x86_64-linux-gnu /usr/lib NO_DEFAULT_PATH)
linas_require_lib(LINAS_LUA_LIB         "lua")
linas_require_lib(LINAS_CJSON_LIB       "cjson")
linas_require_lib(LINAS_SQLITE3_LIB     "sqlite3")
linas_require_lib(LINAS_PUGIXML_LIB     "pugixml")
linas_require_lib(LINAS_ZLIB_LIB        "z;zlib")
linas_require_lib(LINAS_MBEDTLS_LIB     "mbedtls")
linas_require_lib(LINAS_MBEDX509_LIB    "mbedx509")
linas_require_lib(LINAS_MBEDCRYPTO_LIB  "mbedcrypto")
linas_require_lib(LINAS_SODIUM_LIB      "sodium")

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
# x264 是独立库（本地 thirdparty ffmpeg 带 libx264 编译，media/video 按
# LINAS_HAS_X264 链接）；GitHub CI 的 build-deps ffmpeg 不含 x264，此块不可删。
if(LINAS_X264_LIB)
    set(LINAS_HAS_X264 ON)
else()
    set(LINAS_HAS_X264 OFF)
endif()

if(LINAS_AV_INC AND LINAS_AVFORMAT_LIB AND LINAS_AVCODEC_LIB AND LINAS_AVUTIL_LIB AND LINAS_SWSCALE_LIB)
    set(LINAS_HAS_FFMPEG ON)
    message(STATUS "Linas: ffmpeg found, 启用媒体缩略图")
else()
    set(LINAS_HAS_FFMPEG OFF)
    message(WARNING "Linas: 未找到 ffmpeg，媒体缩略图将被禁用")
endif()

# ---- libtorrent（离线下载 BT，可选）----
option(LINAS_WITH_BT "Enable BitTorrent downloads (libtorrent)" ON)
set(LINAS_HAS_BT OFF)
set(LINAS_BT_LINK_LIBS "")
# 注意：不能用 set(LINAS_TORRENT_INC "") 预清空——普通变量会遮蔽 find_path 的
# 缓存结果，导致探测恒失败（GitHub 版踩过的坑）。
if(LINAS_WITH_BT)
    find_path(LINAS_TORRENT_INC NAMES libtorrent/session.hpp
        PATHS "${_linas_prefix}/include" NO_DEFAULT_PATH)
    find_library(LINAS_TORRENT_LIB NAMES torrent-rasterbar
        PATHS "${_linas_prefix}/lib" NO_DEFAULT_PATH)
    if(NOT LINAS_TORRENT_INC OR NOT LINAS_TORRENT_LIB)
        message(WARNING "Linas: 未找到 libtorrent（header/lib），BT 离线下载禁用")
    else()
        set(LINAS_HAS_BT ON)
        # 首选 libtorrent 自装的 CMake 包：目标 LibtorrentRasterbar::torrent-rasterbar
        # 的 INTERFACE 由其构建配置展开（OpenSSL::SSL/Crypto 等），避免手工猜测传递依赖。
        # OpenSSL 解析到前缀内的静态库（前缀 no-shared 构建，且系统只有 libssl.so.3 运行名）。
        set(OPENSSL_ROOT_DIR "${_linas_prefix}")
        set(OPENSSL_USE_STATIC_LIBS ON)
        find_package(LibtorrentRasterbar QUIET CONFIG
            PATHS "${_linas_prefix}/lib/cmake/LibtorrentRasterbar"
                  "${_linas_prefix}/lib64/cmake/LibtorrentRasterbar"
            NO_DEFAULT_PATH)
        if(LibtorrentRasterbar_FOUND)
            message(STATUS "Linas: libtorrent ${LibtorrentRasterbar_VERSION} found (cmake 包), 启用 BT 离线下载")
            list(APPEND LINAS_BT_LINK_LIBS LibtorrentRasterbar::torrent-rasterbar)
            # 静态 libtorrent 自身的 OpenSSL 引用（sha512/hasher 等）在其 cmake 包
            # 的 INTERFACE 里不总是传递 → 显式补上前缀静态库兜底；同时标记
            # LINAS_PREFIX_SSL 让 platform/database 也统一用同一份静态 OpenSSL，
            # 避免系统动态 libssl.so.3 与前缀静态 libssl.a 混链（同进程两份
            # OpenSSL 状态 → BT 会话启动即崩，实测）。
            find_library(LINAS_BT_SSL_LIB    NAMES ssl    PATHS "${_linas_prefix}/lib" "${_linas_prefix}/lib64" NO_DEFAULT_PATH)
            find_library(LINAS_BT_CRYPTO_LIB NAMES crypto PATHS "${_linas_prefix}/lib" "${_linas_prefix}/lib64" NO_DEFAULT_PATH)
            if(LINAS_BT_SSL_LIB AND LINAS_BT_CRYPTO_LIB)
                list(APPEND LINAS_BT_LINK_LIBS ${LINAS_BT_SSL_LIB} ${LINAS_BT_CRYPTO_LIB})
                set(LINAS_PREFIX_SSL ON)
            endif()
            # boost 编译库兜底（未被引用的库链接器自动忽略）
            set(_linas_libsuffix_bak "${CMAKE_FIND_LIBRARY_SUFFIXES}")
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
            foreach(_boost_comp boost_system boost_chrono boost_random boost_filesystem boost_thread boost_date_time)
                find_library(LINAS_BOOST_${_boost_comp}_LIB NAMES ${_boost_comp}
                    PATHS /usr/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu /usr/local/lib)
                if(LINAS_BOOST_${_boost_comp}_LIB)
                    list(APPEND LINAS_BT_LINK_LIBS ${LINAS_BOOST_${_boost_comp}_LIB})
                endif()
            endforeach()
            set(CMAKE_FIND_LIBRARY_SUFFIXES "${_linas_libsuffix_bak}")
        else()
            # 降级：手工查找（旧布局，无 cmake 包时）
            message(STATUS "Linas: libtorrent found (手工链接), 启用 BT 离线下载")
            find_library(LINAS_BT_SSL_LIB    NAMES ssl    PATHS "${_linas_prefix}/lib" "${_linas_prefix}/lib64" NO_DEFAULT_PATH)
            find_library(LINAS_BT_CRYPTO_LIB NAMES crypto PATHS "${_linas_prefix}/lib" "${_linas_prefix}/lib64" NO_DEFAULT_PATH)
            if(NOT LINAS_BT_SSL_LIB OR NOT LINAS_BT_CRYPTO_LIB)
                message(FATAL_ERROR "Linas: BT 已启用但前缀内缺少 OpenSSL 静态库（libssl.a/libcrypto.a），无法链接 libtorrent")
            endif()
            list(APPEND LINAS_BT_LINK_LIBS ${LINAS_TORRENT_LIB} ${LINAS_BT_SSL_LIB} ${LINAS_BT_CRYPTO_LIB})
            set(_linas_libsuffix_bak "${CMAKE_FIND_LIBRARY_SUFFIXES}")
            set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
            foreach(_boost_comp boost_system boost_chrono boost_random boost_filesystem boost_thread boost_date_time)
                find_library(LINAS_BOOST_${_boost_comp}_LIB NAMES ${_boost_comp}
                    PATHS /usr/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu /usr/local/lib)
                if(LINAS_BOOST_${_boost_comp}_LIB)
                    list(APPEND LINAS_BT_LINK_LIBS ${LINAS_BOOST_${_boost_comp}_LIB})
                endif()
            endforeach()
            set(CMAKE_FIND_LIBRARY_SUFFIXES "${_linas_libsuffix_bak}")
        endif()
        message(STATUS "Linas: BT 链接依赖: ${LINAS_BT_LINK_LIBS}")
    endif()
endif()

# ---- 公共平台依赖 ----
# 注意：libuvnetplus.a 在 USE_TLS=ON 下编译，虚表包含 TLS 接口，
#       因此消费方必须一致地定义 USE_TLS；
#       以 TLS_BACKEND=mbedtls 构建时 uvnetplus 还导出 SSH/SFTP（USE_SSH）
#       与 SMB2（USE_SMB）接口。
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
target_compile_definitions(linas_platform INTERFACE USE_TLS USE_SMB)
if(WIN32)
    # 使用静态 libsodium（MSVC 头文件默认按 DLL 导入声明）
    target_compile_definitions(linas_platform INTERFACE SODIUM_STATIC)
else()
    # SSH/SFTP 服务端目前仅在 POSIX 构建（见 uvnetplus 的 USE_SSH）
    target_compile_definitions(linas_platform INTERFACE USE_SSH)
endif()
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
    # libuuid：util 库的 util_guid.o 引用 uuid_generate（uuid-dev 提供静态库）。
    # 该成员未被引用时链接器自动忽略；取静态 .a 保持运行时零依赖。
    set(_linas_uuid_suffix_bak "${CMAKE_FIND_LIBRARY_SUFFIXES}")
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    find_library(LINAS_SYS_UUID_LIB NAMES uuid
        PATHS /usr/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu /usr/local/lib)
    set(CMAKE_FIND_LIBRARY_SUFFIXES "${_linas_uuid_suffix_bak}")
    if(LINAS_SYS_UUID_LIB)
        target_link_libraries(linas_platform INTERFACE ${LINAS_SYS_UUID_LIB})
    endif()
else()
    # libuv / uvnetplus / libmariadb 在 Windows 上依赖的系统库
    target_link_libraries(linas_platform INTERFACE
        ws2_32 iphlpapi psapi userenv user32 shell32 advapi32 ole32
        winmm crypt32 secur32 shlwapi bcrypt)
endif()

# ---- 数据库依赖 ----
# ludb 的各后端通过静态初始化自注册，sqlite 后端必须整档链接。
add_library(linas_database INTERFACE)
target_include_directories(linas_database INTERFACE ${LINAS_LUDB_INC} ${LINAS_SQLITE3_INC})
# ludb 后端靠静态初始化自注册。Linas 通过 database.cpp 中对
# ludb_sqlite_init 的符号引用，强制链接器取出后端归档成员
# （见 src/core/database.cpp），因此无需 --whole-archive。
# 后端引用核心 ludb 的符号，核心库排在后端之后。
# SSL 统一来源：BT 走前缀静态 OpenSSL（build-deps 产物）时，mariadb 等
# 也要用同一份——系统动态 libssl.so.3 与前缀静态 libssl.a 混链会导致
# 同进程两份 OpenSSL 状态，BT 会话启动即崩（实测）。
if(LINAS_PREFIX_SSL)
    target_link_libraries(linas_database INTERFACE
        ${LINAS_LUDB_SQLITE_LIB}
        ${LINAS_LUDB_MYSQL_LIB}
        ${LINAS_LUDB_LIB}
        ${LINAS_SQLITE3_LIB}
        ${LINAS_MARIADB_LIB}
        ${LINAS_BT_SSL_LIB}
        ${LINAS_BT_CRYPTO_LIB}
        ${LINAS_LUA_LIB})
else()
    target_link_libraries(linas_database INTERFACE
        ${LINAS_LUDB_SQLITE_LIB}
        ${LINAS_LUDB_MYSQL_LIB}
        ${LINAS_LUDB_LIB}
        ${LINAS_SQLITE3_LIB}
        ${LINAS_MARIADB_LIB}
        ${LINAS_SYS_SSL_LIB}
        ${LINAS_SYS_CRYPTO_LIB}
        ${LINAS_LUA_LIB})
endif()
