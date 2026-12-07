add_library(linas_video STATIC
    scraper.cpp
    transcoder.cpp
    video_parser.cpp
    audio_store.cpp
    video_store.cpp
    video_library.cpp)

target_include_directories(linas_video PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_video PUBLIC linas_core linas_platform linas_media)
if(LINAS_HAS_FFMPEG)
    target_compile_definitions(linas_video PRIVATE LINAS_HAS_FFMPEG)
    target_link_libraries(linas_video PRIVATE
        ${LINAS_AVFORMAT_LIB} ${LINAS_AVCODEC_LIB} ${LINAS_AVUTIL_LIB}
        ${LINAS_SWSCALE_LIB} ${LINAS_SWRESAMPLE_LIB})
    if(LINAS_HAS_X264)
        target_link_libraries(linas_video PRIVATE ${LINAS_X264_LIB})
    endif()
endif()
