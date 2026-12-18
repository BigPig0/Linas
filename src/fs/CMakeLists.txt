add_library(linas_fs STATIC
    fs_path.cpp
    fs_index.cpp
    fs_journal.cpp
    fs_version.cpp
    fs_blocks.cpp
    fs_trash.cpp
    fs_service.cpp)

target_include_directories(linas_fs PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 文件服务只依赖 core；根/ACL 由 webapi 注入 IRootPolicy，
# 配额与用户信息在 P3.1 写入路径接入 auth/storage。
# 这里保留 auth/storage 依赖以满足后续配额校验，同时避免 fs→share 循环依赖。
target_link_libraries(linas_fs PUBLIC linas_core linas_auth linas_storage)
