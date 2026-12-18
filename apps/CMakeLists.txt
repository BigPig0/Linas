# Linas 的独立可执行程序。
# 每个程序只链接自己所需的功能模块；由于模块通过静态初始化自注册，
# 需要整档链接（--whole-archive）以保证注册代码被保留。
#
# 发布形态：linas-web + linas-share（兼容全量） + FTP/SFTP/SMB 独立服务 + linas-privd。
# WebDAV 继续保留在 linas-web 的 /dav 入口，不再拆独立守护进程。
# linas-media / linas-storage / linas-rdesk 只是单功能调试形态，
# 默认不构建/不安装（-DLINAS_BUILD_DEV_APPS=ON 才构建）。

function(linas_add_app name src)
    add_executable(${name} ${src})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)

    # 整档链接：MSVC 展开为 /WHOLEARCHIVE，GNU 展开为 --whole-archive。
    # CMake >= 3.24 用 LINK_LIBRARY 生成表达式；旧版本（3.16..3.23）回退到
    # 显式链接选项，保证构建机不需要升级 CMake。
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
        foreach(module ${ARGN})
            target_link_libraries(${name} PRIVATE "$<LINK_LIBRARY:WHOLE_ARCHIVE,${module}>")
        endforeach()
    elseif(MSVC)
        foreach(module ${ARGN})
            target_link_libraries(${name} PRIVATE ${module})
            target_link_options(${name} PRIVATE
                "/WHOLEARCHIVE:$<TARGET_FILE:${module}>")
        endforeach()
    else()
        foreach(module ${ARGN})
            target_link_libraries(${name} PRIVATE
                "-Wl,--whole-archive" ${module} "-Wl,--no-whole-archive")
        endforeach()
    endif()
endfunction()

# ---- 发布程序 ----
linas_add_app(linas-share   share/main.cpp   linas_share linas_auth)
# 单协议服务：与 linas-share 共用入口，编译期只改变默认 --service。
# 配置默认读取 ~/.linas/linas.conf，unit 不需要传 --config/--log-config。
linas_add_app(linas-ftp     share/main.cpp   linas_share linas_auth)
linas_add_app(linas-sftp    share/main.cpp   linas_share linas_auth)
linas_add_app(linas-smb     share/main.cpp   linas_share linas_auth)
target_compile_definitions(linas-share PRIVATE LINAS_SHARE_DEFAULT_SERVICE="all")
target_compile_definitions(linas-ftp   PRIVATE LINAS_SHARE_DEFAULT_SERVICE="ftp")
target_compile_definitions(linas-sftp  PRIVATE LINAS_SHARE_DEFAULT_SERVICE="sftp")
target_compile_definitions(linas-smb   PRIVATE LINAS_SHARE_DEFAULT_SERVICE="smb")
linas_add_app(linas-web     web/main.cpp     linas_webapi linas_video linas_media linas_storage
                                             linas_auth linas_download linas_fs linas_sync linas_priv)
linas_add_app(linas-privd   privd/main.cpp   linas_privd)

install(TARGETS linas-share linas-ftp linas-sftp linas-smb linas-web linas-privd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# ---- 调试/单功能程序（默认不构建） ----
if(LINAS_BUILD_DEV_APPS)
    linas_add_app(linas-media   media/main.cpp   linas_media)
    linas_add_app(linas-storage storage/main.cpp linas_storage)
    linas_add_app(linas-rdesk   rdesk/main.cpp   linas_rdesk)
    install(TARGETS linas-media linas-storage linas-rdesk
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
