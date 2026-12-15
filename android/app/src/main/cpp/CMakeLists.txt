# 远控（远程桌面）原生桥：复用 Linas/client/core 的 rdesk 会话核心。
#
# 只编「信令 + 中继 + Message 会话」这几个源文件，不带 http_client/linas_api
# （它们依赖 OpenSSL 与 cJSON，Android 侧用 Kotlin 的 core-api 走 REST）。
# 因此这里不定义 RDCORE_TLS，ws_client 走纯 ws:// 分支（与客户端
# 「暂不支持自签证书」的既有约定一致，部署在隧道/局域网内）。

cmake_minimum_required(VERSION 3.22)
project(linasrd CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# android/app/src/main/cpp → 仓库根（Linas）
set(LINAS_ANDROID_CPP ${CMAKE_CURRENT_SOURCE_DIR})
set(LINAS_ROOT ${LINAS_ANDROID_CPP}/../../../../..)
set(RDCORE_DIR ${LINAS_ROOT}/client/core)
set(NANOPB_DIR ${LINAS_ANDROID_CPP}/thirdparty/nanopb)

# nanopb 运行时随 App 一起编（仓库里没有可用的安装前缀；版本与 proto/gen 一致）
add_library(nanopb STATIC
    ${NANOPB_DIR}/pb_common.c
    ${NANOPB_DIR}/pb_decode.c
    ${NANOPB_DIR}/pb_encode.c)
target_include_directories(nanopb PUBLIC ${NANOPB_DIR})

add_library(rdcore STATIC
    ${RDCORE_DIR}/src/rdesk_link.cpp
    ${RDCORE_DIR}/src/rdesk_session.cpp
    ${RDCORE_DIR}/src/rdesk_proto.cpp
    ${RDCORE_DIR}/src/compress.cpp
    ${RDCORE_DIR}/thirdparty/zstddeclib.c
    ${RDCORE_DIR}/src/ws_client.cpp
    ${RDCORE_DIR}/src/net.cpp
    ${RDCORE_DIR}/src/random.cpp
    ${RDCORE_DIR}/proto/gen/rendezvous.pb.c
    ${RDCORE_DIR}/proto/gen/message.pb.c)
target_include_directories(rdcore PUBLIC
    ${RDCORE_DIR}/include
    ${RDCORE_DIR}/proto/gen)
target_link_libraries(rdcore PUBLIC nanopb)

add_library(linasrd SHARED rdcore_jni.cpp)
target_link_libraries(linasrd rdcore android log)
