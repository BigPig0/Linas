add_library(linas_backup STATIC
    backup_index.cpp
    bandwidth.cpp
    backup_manager.cpp)

target_include_directories(linas_backup PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_backup PUBLIC linas_core)
