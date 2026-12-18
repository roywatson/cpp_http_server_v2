cmake_minimum_required(VERSION 3.25)

option(HTTP_BUILD_FUZZERS "Build libFuzzer targets (needs LLVM Clang, not Apple's)" OFF)

# libFuzzer ships with LLVM's Clang but not with Apple's or with GCC, so a
# fuzzing build picks LLVM's clang++ unless a compiler was chosen already.
# This must happen before project() selects the compiler. Homebrew's LLVM is
# keg-only, so look there before PATH, where clang++ is Apple's.
if(HTTP_BUILD_FUZZERS AND NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX})
    find_program(HTTP_FUZZ_CXX NAMES clang++ HINTS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin)
    if(HTTP_FUZZ_CXX)
        set(CMAKE_CXX_COMPILER "${HTTP_FUZZ_CXX}")
    endif()
endif()

project(cpp_http_server
    VERSION 2.0.0
    DESCRIPTION "A small HTTP/1.1 server in modern C++20"
    LANGUAGES CXX)

# ---- Options ----------------------------------------------------------------

option(HTTP_BUILD_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})
option(HTTP_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" ON)
option(HTTP_ENABLE_CLANG_TIDY "Run clang-tidy on project sources while compiling" OFF)
option(HTTP_ENABLE_HTTP2 "Build HTTP/2 (HPACK and http2::Session) into the event loops" ON)

set(HTTP_SANITIZER "" CACHE STRING "Sanitizer to build with: '', 'address' (ASan+UBSan) or 'thread'")
set_property(CACHE HTTP_SANITIZER PROPERTY STRINGS "" address thread)

# ---- Global settings --------------------------------------------------------

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(ProjectOptions)
include(Format)

# ---- Targets ----------------------------------------------------------------

# OpenSSL 3.0 or later, for TLS. On Linux, the libssl-dev package. macOS has
# none of its own (only LibreSSL's command-line tool), so Homebrew's is used
# unless OPENSSL_ROOT_DIR says otherwise. It is keg-only, hence the search.
if(APPLE AND NOT OPENSSL_ROOT_DIR AND NOT DEFINED ENV{OPENSSL_ROOT_DIR})
    foreach(prefix /opt/homebrew/opt/openssl /opt/homebrew/opt/openssl@3
                   /usr/local/opt/openssl /usr/local/opt/openssl@3)
        if(EXISTS "${prefix}/include/openssl/ssl.h")
            set(OPENSSL_ROOT_DIR "${prefix}")
            break()
        endif()
    endforeach()
endif()

add_subdirectory(src)
add_subdirectory(app)

if(HTTP_BUILD_TESTS OR HTTP_BUILD_FUZZERS)
    enable_testing()
endif()
if(HTTP_BUILD_TESTS)
    add_subdirectory(tests)
endif()
# Fuzzers in a fuzzing build; replays of their saved inputs in a test build.
if(HTTP_BUILD_TESTS OR HTTP_BUILD_FUZZERS)
    add_subdirectory(fuzz)
endif()
