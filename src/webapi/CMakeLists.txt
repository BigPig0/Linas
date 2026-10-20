add_library(linas_webapi STATIC
    api_server.cpp
    share_links.cpp
    zip_stream.cpp)

target_include_directories(linas_webapi PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# Web API 通过 FindModule 聚合各功能模块的数据
target_link_libraries(linas_webapi PUBLIC
    linas_core
    linas_metadata
    linas_storage
    linas_auth
    linas_media linas_video
    linas_backup
    linas_share)
