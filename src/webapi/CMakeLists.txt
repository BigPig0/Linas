add_library(linas_webapi STATIC
    api_server.cpp          # 核心：生命周期、鉴权、路由分派
    api_server_media.cpp    # 相册/媒体库/AI/去重/转封装
    api_server_video.cpp    # 影视/音乐库、字幕
    api_server_files.cpp    # 文件管理器、回收站、分享链接、公开页
    api_server_admin.cpp    # 用户/会话/Token/2FA/设置/审计/系统/存储/备份
    api_server_mounts.cpp   # 远程存储挂载（OpenList 式）
    api_server_download.cpp # 离线下载（BT / HTTP）
    api_server_rdesk.cpp    # 远程桌面：RustDesk 客户端 API + 管理页数据
    share_links.cpp
    zip_stream.cpp
    fs_policy.cpp
    api_server_upload.cpp
    api_server_sync.cpp)

target_include_directories(linas_webapi PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Web API 通过 FindModule 聚合各功能模块的数据
target_link_libraries(linas_webapi PUBLIC
    linas_core
    linas_metadata
    linas_storage
    linas_auth
    linas_media linas_video
    linas_backup
    linas_share
    linas_mount
    linas_download
    linas_rdesk
    linas_fs
    linas_sync)
