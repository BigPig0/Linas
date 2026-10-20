add_library(linas_video STATIC
    scraper.cpp
    video_parser.cpp
    video_store.cpp
    video_library.cpp)

target_include_directories(linas_video PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_video PUBLIC linas_core linas_platform linas_media)
if(LINAS_HAS_FFMPEG)
    target_compile_definitions(linas_video PRIVATE LINAS_HAS_FFMPEG)
endif()
