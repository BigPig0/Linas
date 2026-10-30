# Linas 测试：单元测试（linas_test_runner）+ 端到端冒烟（ctest 调用 Python 脚本）

add_executable(linas_test_runner
    test_runner.cpp
    test_core.cpp
    test_share.cpp
    test_media.cpp
    test_backup.cpp
    test_video.cpp
    test_mount.cpp)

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
    linas_webapi)

add_test(NAME linas_unit COMMAND linas_test_runner)
set_tests_properties(linas_unit PROPERTIES TIMEOUT 300)

# ---- 端到端冒烟：真实进程 + 真实 HTTP/FTP/SMB 客户端 ----
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND AND LINAS_BUILD_APPS)
    add_test(NAME linas_e2e
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e/smoke.py
                --web $<TARGET_FILE:linas-web>
                --share $<TARGET_FILE:linas-share>
                --conf ${CMAKE_SOURCE_DIR}/conf/linas.conf
                --www ${CMAKE_SOURCE_DIR}/www)
    set_tests_properties(linas_e2e PROPERTIES TIMEOUT 600 RUN_SERIAL TRUE)

    add_test(NAME linas_notify
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/e2e/notify.py
                --web $<TARGET_FILE:linas-web>
                --conf ${CMAKE_SOURCE_DIR}/conf/linas.conf
                --www ${CMAKE_SOURCE_DIR}/www)
    set_tests_properties(linas_notify PROPERTIES TIMEOUT 300 RUN_SERIAL TRUE)
endif()
