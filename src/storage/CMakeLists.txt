add_library(linas_storage STATIC
    storage_manager.cpp)

target_include_directories(linas_storage PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_storage PUBLIC linas_core linas_priv)
