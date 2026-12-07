set(LINAS_MOUNT_SOURCES
    aliyun_driver.cpp
    baidu_driver.cpp
    cloud_http.cpp
    ftp_driver.cpp
    google_driver.cpp
    local_driver.cpp
    s3_driver.cpp
    sha256.cpp
    onedrive_driver.cpp
    pan123_driver.cpp
    quark_driver.cpp
    pan115_driver.cpp
    smb_driver.cpp
    mount_manager.cpp
    mount_util.cpp
    webdav_driver.cpp)

# SFTP 挂载驱动依赖 uvnetplus 的 SSH 客户端；该模块目前仅 POSIX 构建。
if(NOT WIN32)
    list(APPEND LINAS_MOUNT_SOURCES sftp_driver.cpp)
endif()

add_library(linas_mount STATIC ${LINAS_MOUNT_SOURCES})

target_include_directories(linas_mount PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_mount PUBLIC linas_core)
