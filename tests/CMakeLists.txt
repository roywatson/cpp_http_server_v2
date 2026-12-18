include(FetchContent)

# SYSTEM marks Catch2's headers as system headers, so our strict warnings
# don't fire on third-party code.
FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG        v3.16.1
    GIT_SHALLOW    TRUE
    SYSTEM)
FetchContent_MakeAvailable(Catch2)

add_executable(http_tests
    support/gunzip.cpp
    support/http_client.cpp
    support/net.cpp
    support/tls.cpp
    app_routes_test.cpp
    compression_test.cpp
    conditional_test.cpp
    http_date_test.cpp
    listener_test.cpp
    logger_test.cpp
    middleware_test.cpp
    options_test.cpp
    poller_test.cpp
    range_test.cpp
    reload_test.cpp
    request_parser_test.cpp
    request_test.cpp
    response_test.cpp
    router_test.cpp
    server_test.cpp
    shutdown_signals_test.cpp
    socket_test.cpp
    static_files_test.cpp
    stress_test.cpp
    task_test.cpp
    thread_pool_test.cpp
    tls_test.cpp
    url_test.cpp
    version_test.cpp)
# HTTP/2 is optional (HTTP_ENABLE_HTTP2), and so are its tests.
if(HTTP_ENABLE_HTTP2)
    target_sources(http_tests PRIVATE support/http2.cpp hpack_test.cpp http2_server_test.cpp
                                      http2_test.cpp)
endif()
target_include_directories(http_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
# http_app brings in http::core.
# zlib, to check compressed bodies independently of the server's encoder.
find_package(ZLIB REQUIRED)
# And OpenSSL, for a TLS client and test certificates (found as for http_core).
find_package(OpenSSL 3.0 REQUIRED)
target_link_libraries(http_tests PRIVATE http_app Catch2::Catch2WithMain ZLIB::ZLIB OpenSSL::SSL
                                         OpenSSL::Crypto)

http_configure_target(http_tests)

list(APPEND CMAKE_MODULE_PATH "${catch2_SOURCE_DIR}/extras")
include(Catch)
# A concurrency bug can make a test hang rather than fail; the timeout turns
# that into a failure.
catch_discover_tests(http_tests PROPERTIES TIMEOUT 60)
