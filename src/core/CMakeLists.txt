add_library(linas_core STATIC
    log.cpp
    config.cpp
    config_writer.cpp
    memctrl.cpp
    notify.cpp
    schema.cpp
    settings_store.cpp
    scheduler.cpp
    database.cpp
    sql.cpp
    event_bus.cpp
    module_registry.cpp
    application.cpp)

target_include_directories(linas_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(linas_core PUBLIC linas_platform linas_database)
