# The app's own code, as a library so the tests can link it.
add_library(http_app STATIC
    options.cpp
    reload_signal.cpp
    routes.cpp
    shutdown_signals.cpp
    tls_reload.cpp)
target_include_directories(http_app PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(http_app PUBLIC http::core)
http_configure_target(http_app)

add_executable(cpp_http_server main.cpp)
target_link_libraries(cpp_http_server PRIVATE http_app)
http_configure_target(cpp_http_server)
