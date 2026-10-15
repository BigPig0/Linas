# Linas 的多个独立可执行程序。
# 每个程序只链接自己所需的功能模块。

add_executable(linas-media media/main.cpp)
target_include_directories(linas-media PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(linas-media PRIVATE linas_media)

add_executable(linas-storage storage/main.cpp)
target_include_directories(linas-storage PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(linas-storage PRIVATE linas_storage)

add_executable(linas-share share/main.cpp)
target_include_directories(linas-share PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(linas-share PRIVATE linas_share linas_auth)

add_executable(linas-web web/main.cpp)
target_include_directories(linas-web PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
target_link_libraries(linas-web PRIVATE linas_webapi linas_media linas_storage linas_auth)

install(TARGETS linas-media linas-storage linas-share linas-web
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
