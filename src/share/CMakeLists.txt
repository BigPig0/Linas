add_library(linas_share STATIC
    share_access.cpp
    share_config.cpp
    share_edit.cpp
    share_manager.cpp
    ntlm_source.cpp
    trash.cpp
    webdav_share.cpp)

target_include_directories(linas_share PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

# 共享服务接入统一认证（auth 模块）与硬配额校验（storage 模块）
target_link_libraries(linas_share PUBLIC linas_core linas_auth linas_storage)
