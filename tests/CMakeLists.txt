# Linas 测试：单元测试（linas_test_runner）+ 端到端冒烟（ctest 调用 Python 脚本）

add_executable(linas_test_runner
    test_runner.cpp
    test_core.cpp
    test_share.cpp
    test_media.cpp
    test_backup.cpp
    test_video.cpp
    test_mount.cpp
    test_download.cpp
    test_fs.cpp
    test_sync.cpp
    test_priv.cpp
    test_smb.cpp)

target_include_directories(linas_test_runner PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(linas_test_runner PRIVATE
    LINAS_TEST_FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
# 缩略图用例依赖 ffmpeg（未启用时跳过视频解码断言，只验证降级路径）
if(LINAS_HAS_FFMPEG AND LINAS_WITH_THUMBNAILS)
    target_compile_definitions(linas_test_runner PRIVATE LINAS_TEST_HAS_THUMBNAILS)
endif()

target_link_libraries(linas_test_runner PRIVATE
    linas_core
    linas_metadata
    linas_storage
    linas_auth
    linas_media
    linas_video
    linas_backup
    linas_share
    linas_mount
    linas_download
    linas_fs
    linas_sync
    linas_priv
    linas_privd
    linas_webapi)

add_test(NAME linas_unit COMMAND linas_test_runner)
set_tests_properties(linas_unit PROPERTIES TIMEOUT 300)

# ---- 离线下载 e2e 的本地做种器（仅测试用，BT 未启用时不构建）----
if(LINAS_HAS_BT)
    add_executable(linas-bt-seed bt_seed.cpp)
    target_include_directories(linas-bt-seed PRIVATE ${LINAS_TORRENT_INC})
    target_compile_options(linas-bt-seed PRIVATE
        -DTORRENT_LINKING_SHARED
        -DBOOST_ASIO_ENABLE_CANCELIO
        -DBOOST_ASIO_NO_DEPRECATED
        -DTORRENT_NO_DEPRECATE
        -DTORRENT_USE_OPENSSL
        -DTORRENT_USE_LIBCRYPTO
        -DTORRENT_SSL_PEERS
        -DOPENSSL_NO_SSL2
        -DBOOST_ALL_NO_LIB)
    # 静态 libtorrent 需要显式带上它的传递依赖（OpenSSL/boost），
    # 动态库时代由 .so 自带，缺了会报 SHA1_* 未定义
    target_link_libraries(linas-bt-seed PRIVATE ${LINAS_TORRENT_LIB} ${LINAS_BT_LINK_LIBS})
endif()

# ---- 端到端冒烟：真实进程 + 真实 HTTP/FTP/SMB 客户端 ----
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND LINAS_BUILD_APPS)
    add_test(NAME linas_e2e
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e/smoke.py
                --web $<TARGET_FILE:linas-web>
                --ftp $<TARGET_FILE:linas-ftp>
                --sftp $<TARGET_FILE:linas-sftp>
                --smb $<TARGET_FILE:linas-smb>
                --conf ${CMAKE_SOURCE_DIR}/conf/linas.conf
                --www ${CMAKE_SOURCE_DIR}/www)
    set_tests_properties(linas_e2e PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)

    add_test(NAME linas_notify
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e/notify.py
                --web $<TARGET_FILE:linas-web>
                --conf ${CMAKE_SOURCE_DIR}/conf/linas.conf
                --www ${CMAKE_SOURCE_DIR}/www)
    set_tests_properties(linas_notify PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)

    add_test(NAME linas_download
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e/download.py
                --web $<TARGET_FILE:linas-web>
                --conf ${CMAKE_SOURCE_DIR}/conf/linas.conf
                --www ${CMAKE_SOURCE_DIR}/www)
    set_tests_properties(linas_download PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()
