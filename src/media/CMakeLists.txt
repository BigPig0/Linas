add_library(linas_media STATIC
    file_signature.cpp
    geo_index.cpp
    exif_parser.cpp
    media_scanner.cpp
    thumbnail.cpp
    media_library.cpp
    remux.cpp
    third_party/easyexif/exif.cpp)

target_include_directories(linas_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
# 内置的 easyexif 仅在模块内部使用
target_include_directories(linas_media PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/easyexif)

target_link_libraries(linas_media PUBLIC linas_core linas_metadata)

# 缩略图：ffmpeg（可选；可用 -DLINAS_WITH_THUMBNAILS=OFF 关闭以减小体积）
if(LINAS_HAS_FFMPEG AND LINAS_WITH_THUMBNAILS)
    target_include_directories(linas_media PRIVATE ${LINAS_AV_INC})
    target_compile_definitions(linas_media PRIVATE LINAS_HAS_FFMPEG)
    target_link_libraries(linas_media PUBLIC
        ${LINAS_AVFORMAT_LIB}
        ${LINAS_AVCODEC_LIB}
        ${LINAS_SWSCALE_LIB}
        ${LINAS_SWRESAMPLE_LIB}
        ${LINAS_AVUTIL_LIB}
        ${LINAS_ZLIB_LIB})
    if(LINAS_HAS_X264)
        target_link_libraries(linas_media PUBLIC ${LINAS_X264_LIB})
    endif()
    if(NOT WIN32)
        target_link_libraries(linas_media PUBLIC m)
    endif()
endif()
