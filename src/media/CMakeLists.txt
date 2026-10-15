add_library(linas_media STATIC
    file_signature.cpp
    exif_parser.cpp
    media_scanner.cpp
    media_library.cpp
    third_party/easyexif/exif.cpp)

target_include_directories(linas_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# 内置的 easyexif 仅在模块内部使用
target_include_directories(linas_media PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/easyexif)

target_link_libraries(linas_media PUBLIC linas_core linas_metadata)
