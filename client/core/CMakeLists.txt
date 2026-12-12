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

add_library(rdcore STATIC
    src/signaling_client.cpp
    src/ws_client.cpp
    src/rdesk_link.cpp
    src/rdesk_session.cpp
    src/config.cpp
    src/random.cpp
    src/net.cpp
    src/http_client.cpp
    src/linas_api.cpp
    proto/gen/rendezvous.pb.c
    proto/gen/message.pb.c)

# cJSON（安装前缀：include/cjson/cJSON.h + libcjson.a，与 Linas webapi 一致）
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

target_include_directories(rdcore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/proto/gen
    ${NANOPB_INCLUDE_DIR}
    ${CJSON_INCLUDE_DIR})
target_link_libraries(rdcore PUBLIC ${NANOPB_LIB} ${CJSON_LIB})

# OpenSSL（安装前缀，客户端 HTTPS 用；隧道/服务端实测仅放行 OpenSSL 指纹）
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

if(WIN32)
    target_compile_definitions(rdcore PUBLIC
        _WIN32_WINNT=0x0601 NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(rdcore PUBLIC ws2_32 bcrypt)
endif()
