add_library(linas_metadata STATIC
    metadata.cpp)

target_include_directories(linas_metadata PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_metadata PUBLIC linas_core)
