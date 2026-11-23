# Linas 的独立可执行程序。
# 每个程序只链接自己所需的功能模块；由于模块通过静态初始化自注册，
# 需要整档链接（--whole-archive）以保证注册代码被保留。
#
# 发布形态只有 3 个：linas-web + linas-share（普通用户）+ linas-privd（root）。
# linas-media / linas-storage / linas-rdesk 只是单功能调试形态，
# 默认不构建/不安装（-DLINAS_BUILD_DEV_APPS=ON 才构建）。

function(linas_add_app name src)
    add_executable(${name} ${src})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)

    if(MSVC)
        foreach(module ${ARGN})
            target_link_libraries(${name} PRIVATE "/WHOLEARCHIVE:$<TARGET_FILE:${module}>")
        endforeach()
        target_link_libraries(${name} PRIVATE ${ARGN})
    else()
        target_link_libraries(${name} PRIVATE
            "-Wl,--whole-archive" ${ARGN} "-Wl,--no-whole-archive")
    endif()
endfunction()

# ---- 发布程序 ----
linas_add_app(linas-share   share/main.cpp   linas_share linas_auth)
linas_add_app(linas-smb     smb/main.cpp     linas_share linas_auth)
linas_add_app(linas-web     web/main.cpp     linas_webapi linas_video linas_media linas_storage
                                             linas_auth linas_download linas_fs linas_sync linas_priv)
linas_add_app(linas-privd   privd/main.cpp   linas_privd)

install(TARGETS linas-share linas-smb linas-web linas-privd
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# ---- 调试/单功能程序（默认不构建） ----
if(LINAS_BUILD_DEV_APPS)
    linas_add_app(linas-media   media/main.cpp   linas_media)
    linas_add_app(linas-storage storage/main.cpp linas_storage)
    linas_add_app(linas-rdesk   rdesk/main.cpp   linas_rdesk)
    install(TARGETS linas-media linas-storage linas-rdesk
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
