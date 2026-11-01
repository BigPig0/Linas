add_library(linas_mount STATIC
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
    sftp_driver.cpp
    smb_driver.cpp
    mount_manager.cpp
    mount_util.cpp
    webdav_driver.cpp)

target_include_directories(linas_mount PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_mount PUBLIC linas_core)
