# Linas 的多个独立可执行程序。
# 每个程序只链接自己所需的功能模块；由于模块通过静态初始化自注册，
# 需要整档链接（--whole-archive）以保证注册代码被保留。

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

linas_add_app(linas-media   media/main.cpp   linas_media)
linas_add_app(linas-storage storage/main.cpp linas_storage)
linas_add_app(linas-share   share/main.cpp   linas_share linas_auth)
linas_add_app(linas-web     web/main.cpp     linas_webapi linas_video linas_media linas_storage linas_auth linas_download linas_fs linas_sync)
linas_add_app(linas-rdesk   rdesk/main.cpp   linas_rdesk)

install(TARGETS linas-media linas-storage linas-share linas-web linas-rdesk
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
