# rdesk —— RustDesk 服务端 C++ 移植（信令 hbbs + 中继 hbbr + 精简 API）
# 设计文档: doc/rustdesk_server_cpp_port.md
# 生成代码 gen/rendezvous.pb.{c,h} 已提交入库（生成脚本 proto/gen_rendezvous.sh）

# ---- nanopb（安装前缀 include/nanopb + libprotobuf-nanopb）----
find_path(NANOPB_INCLUDE_DIR pb.h
    PATHS ${CMAKE_INSTALL_PREFIX}/include/nanopb
          ${CMAKE_INSTALL_PREFIX}/include
    NO_DEFAULT_PATH)
find_library(NANOPB_LIB protobuf-nanopb
    PATHS ${CMAKE_INSTALL_PREFIX}/lib
    NO_DEFAULT_PATH)
if(NOT NANOPB_INCLUDE_DIR OR NOT NANOPB_LIB)
    message(FATAL_ERROR "rdesk: 未找到 nanopb（先构建安装 thirdparty/nanopb 到安装前缀）")
endif()
message(STATUS "rdesk: nanopb ${NANOPB_INCLUDE_DIR} / ${NANOPB_LIB}")

add_library(linas_rdesk STATIC
    rdesk_server.cpp
    crypto/key_store.cpp
    rendezvous/addr_mangle.cpp
    rendezvous/peer_registry.cpp
    rendezvous/rendezvous_udp.cpp
    rendezvous/tcp_signaling.cpp
    relay/relay_hub.cpp
    relay/relay_server.cpp
    ws/ws_relay.cpp
    ws/ws_signaling.cpp
    ws/ws_util.cpp
    proto/gen/rendezvous.pb.c)

target_include_directories(linas_rdesk
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/proto/gen
            ${NANOPB_INCLUDE_DIR}
    PRIVATE ${LINAS_SODIUM_INC})

target_link_libraries(linas_rdesk
    PUBLIC  linas_core
    PRIVATE ${NANOPB_LIB} ${LINAS_SODIUM_LIB})

# ---- golden test（84 字节真实抓包往返） ----
if(LINAS_BUILD_TESTS)
    add_executable(linas-rdesk-tests tests/rdesk_golden_test.cpp)
    target_link_libraries(linas-rdesk-tests PRIVATE linas_rdesk)
    add_test(NAME rdesk_golden_test COMMAND linas-rdesk-tests)

    add_executable(linas-rdesk-ws-tests tests/rdesk_ws_test.cpp)
    target_link_libraries(linas-rdesk-ws-tests PRIVATE linas_rdesk)
    add_test(NAME rdesk_ws_test COMMAND linas-rdesk-ws-tests)
endif()
