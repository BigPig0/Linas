add_library(linas_download STATIC
    download_manager.cpp
    download_store.cpp
    download_task.cpp
    destination.cpp
    bt_engine.cpp
    http_engine.cpp)

target_include_directories(linas_download PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 目标位置解析复用 share 的路径安全工具；配额/用户信息走 auth + storage。
# 本地文件夹（mount:<id>）通过 mount 模块取真实目录并复核权限。
# 落位后通过 CFileService::IndexTree 写入文件索引（fs 未加载时自动跳过）。
target_link_libraries(linas_download PUBLIC
    linas_core
    linas_auth
    linas_storage
    linas_share
    linas_mount
    linas_fs
    linas_media)

# BT 引擎（libtorrent）：找不到时 bt_engine.cpp 走空实现，HTTP 直链不受影响。
if(LINAS_HAS_BT)
    target_compile_definitions(linas_download PRIVATE LINAS_WITH_BT=1)
    target_include_directories(linas_download PRIVATE ${LINAS_TORRENT_INC})
    # 与 libtorrent 的 pkg-config Cflags 保持一致（ABI/SSL 相关）；
    # BOOST_ASIO_HEADER_ONLY 与 build-deps.sh 构建 libtorrent 时的宏保持一致，
    # 避免 asio 错误类别符号引用 libboost_asio 编译库（静态分发不带）。
    target_compile_options(linas_download PRIVATE
        -DTORRENT_LINKING_SHARED
        -DBOOST_ASIO_HEADER_ONLY
        -DBOOST_ASIO_ENABLE_CANCELIO
        -DBOOST_ASIO_NO_DEPRECATED
        -DTORRENT_NO_DEPRECATE
        -DTORRENT_USE_OPENSSL
        -DTORRENT_USE_LIBCRYPTO
        -DTORRENT_SSL_PEERS
        -DOPENSSL_NO_SSL2
        -DBOOST_ALL_NO_LIB)
    target_link_libraries(linas_download PRIVATE ${LINAS_TORRENT_LIB})
    # 静态 libtorrent 的传递依赖（Boost 静态库与前缀内 OpenSSL；未引用时为空自动跳过）
    foreach(_bt_dep ${LINAS_BT_EXTRA_LIBS})
        target_link_libraries(linas_download PRIVATE ${_bt_dep})
    endforeach()
endif()
