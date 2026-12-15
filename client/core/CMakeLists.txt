# rdcore —— 平台无关会话核心（M0：rendezvous 信令客户端）
# nanopb 从安装前缀取（include/nanopb + libprotobuf-nanopb，与 Linas 服务端一致）
find_path(NANOPB_INCLUDE_DIR pb.h
    PATHS ${CMAKE_INSTALL_PREFIX}/include/nanopb
          ${CMAKE_INSTALL_PREFIX}/include
    NO_DEFAULT_PATH)
find_library(NANOPB_LIB protobuf-nanopb
    PATHS ${CMAKE_INSTALL_PREFIX}/lib
    NO_DEFAULT_PATH)
if(NOT NANOPB_INCLUDE_DIR OR NOT NANOPB_LIB)
    message(FATAL_ERROR "rdcore: 未找到 nanopb（先构建安装 thirdparty/nanopb 到安装前缀）")
endif()
message(STATUS "rdcore: nanopb ${NANOPB_INCLUDE_DIR} / ${NANOPB_LIB}")

# TLS 可选：关闭时只支持 ws://（Android 复用核心、不带 OpenSSL 的场景）
option(RDCORE_TLS "启用 wss/https（依赖 OpenSSL）" ON)

set(RDCORE_SOURCES
    src/signaling_client.cpp
    src/ws_client.cpp
    src/rdesk_link.cpp
    src/rdesk_session.cpp
    src/rdesk_proto.cpp
    src/compress.cpp
    thirdparty/zstddeclib.c
    src/config.cpp
    src/random.cpp
    src/net.cpp
    proto/gen/rendezvous.pb.c
    proto/gen/message.pb.c)
if(RDCORE_TLS)
    # http_client / linas_api 只服务桌面端 REST，且直接依赖 OpenSSL 与 cJSON
    list(APPEND RDCORE_SOURCES src/http_client.cpp src/linas_api.cpp)
endif()

add_library(rdcore STATIC ${RDCORE_SOURCES})

# cJSON（安装前缀：include/cjson/cJSON.h + libcjson.a，与 Linas webapi 一致）
# 只有 linas_api.cpp 用它；关闭 TLS 时该源文件不参与编译。
if(RDCORE_TLS)
    find_path(CJSON_INCLUDE_DIR cJSON.h
        PATHS ${CMAKE_INSTALL_PREFIX}/include/cjson
              ${CMAKE_INSTALL_PREFIX}/include
        NO_DEFAULT_PATH)
    find_library(CJSON_LIB cjson
        PATHS ${CMAKE_INSTALL_PREFIX}/lib
        NO_DEFAULT_PATH)
    if(NOT CJSON_INCLUDE_DIR OR NOT CJSON_LIB)
        message(FATAL_ERROR "rdcore: 未找到 cJSON（先安装到前缀）")
    endif()
endif()

target_include_directories(rdcore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/proto/gen
    ${NANOPB_INCLUDE_DIR})
target_link_libraries(rdcore PUBLIC ${NANOPB_LIB})

if(RDCORE_TLS)
    target_include_directories(rdcore PUBLIC ${CJSON_INCLUDE_DIR})
    target_link_libraries(rdcore PUBLIC ${CJSON_LIB})
endif()

# OpenSSL（安装前缀，客户端 HTTPS 用；隧道/服务端实测仅放行 OpenSSL 指纹）
if(RDCORE_TLS)
    find_path(OPENSSL_INCLUDE_DIR openssl/ssl.h
        PATHS ${CMAKE_INSTALL_PREFIX}/include
        NO_DEFAULT_PATH)
    find_library(OPENSSL_SSL_LIB NAMES ssl libssl
        PATHS ${CMAKE_INSTALL_PREFIX}/lib
        NO_DEFAULT_PATH)
    find_library(OPENSSL_CRYPTO_LIB NAMES crypto libcrypto
        PATHS ${CMAKE_INSTALL_PREFIX}/lib
        NO_DEFAULT_PATH)
    if(NOT OPENSSL_INCLUDE_DIR OR NOT OPENSSL_SSL_LIB OR NOT OPENSSL_CRYPTO_LIB)
        message(FATAL_ERROR "rdcore: 未找到 OpenSSL（先构建安装 openssl 到安装前缀）")
    endif()
    message(STATUS "rdcore: openssl ${OPENSSL_INCLUDE_DIR} / ${OPENSSL_SSL_LIB}")
    target_include_directories(rdcore PUBLIC ${OPENSSL_INCLUDE_DIR})
    target_link_libraries(rdcore PUBLIC ${OPENSSL_SSL_LIB} ${OPENSSL_CRYPTO_LIB})
    target_compile_definitions(rdcore PUBLIC RDCORE_TLS)
else()
    message(STATUS "rdcore: RDCORE_TLS=OFF，仅支持 ws:// 信令/中继")
endif()

if(WIN32)
    target_compile_definitions(rdcore PUBLIC
        _WIN32_WINNT=0x0601 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(rdcore PUBLIC ws2_32 bcrypt)
endif()
