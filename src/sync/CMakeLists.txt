add_library(linas_sync STATIC
    sync_service.cpp
    sync_ignore.cpp)

target_include_directories(linas_sync PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 设备/文件夹/游标与增量查询；文件写入仍走 linas_fs，
# 共享白名单与 ACL 复用 linas_share / linas_auth。
target_link_libraries(linas_sync PUBLIC
    linas_core
    linas_auth
    linas_fs
    linas_share)
