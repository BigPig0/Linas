add_library(linas_auth STATIC
    acl_provider.cpp
    auth_manager.cpp)

target_include_directories(linas_auth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_auth PUBLIC linas_core)
