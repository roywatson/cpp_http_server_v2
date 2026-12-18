add_library(http_core STATIC
    conditional.cpp
    connection.cpp
    event_loop.cpp
    gzip.cpp
    headers.cpp
    http_date.cpp
    listener.cpp
    logger.cpp
    middleware.cpp
    mime.cpp
    range.cpp
    request.cpp
    request_parser.cpp
    response.cpp
    router.cpp
    server.cpp
    socket.cpp
    static_files.cpp
    status.cpp
    thread_pool.cpp
    tls.cpp
    transport.cpp
    url.cpp
    version.cpp)
add_library(http::core ALIAS http_core)

# HTTP/2 is optional (HTTP_ENABLE_HTTP2): without it the event loops serve
# HTTP/1.1 only, and none of HPACK or the HTTP/2 session is compiled.
if(HTTP_ENABLE_HTTP2)
    target_sources(http_core PRIVATE hpack.cpp http2.cpp)
endif()

# http/config.hpp records how the library was built, for its users too.
configure_file("${PROJECT_SOURCE_DIR}/cmake/config.hpp.in"
               "${PROJECT_BINARY_DIR}/include/http/config.hpp" @ONLY)

# One Poller backend per platform, chosen here rather than with #ifdefs
# scattered through one file.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(http_core PRIVATE poller_epoll.cpp)
elseif(APPLE OR CMAKE_SYSTEM_NAME MATCHES "BSD")
    target_sources(http_core PRIVATE poller_kqueue.cpp)
else()
    message(FATAL_ERROR "No Poller backend for ${CMAKE_SYSTEM_NAME}: need epoll or kqueue")
endif()

target_include_directories(http_core PUBLIC "${PROJECT_SOURCE_DIR}/include"
                                             "${PROJECT_BINARY_DIR}/include")

# zlib, for gzip compression (http::compression()). Part of the macOS SDK;
# on Linux, the zlib1g-dev package.
find_package(ZLIB REQUIRED)
target_link_libraries(http_core PRIVATE ZLIB::ZLIB)

# OpenSSL 3.0 or later, for TLS: see the top-level CMakeLists.txt.
find_package(OpenSSL 3.0 REQUIRED)
target_link_libraries(http_core PRIVATE OpenSSL::SSL OpenSSL::Crypto)
target_compile_features(http_core PUBLIC cxx_std_20)
target_compile_definitions(http_core PRIVATE HTTP_VERSION_STRING="${PROJECT_VERSION}")

http_configure_target(http_core)
