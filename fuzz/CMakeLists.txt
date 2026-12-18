# Fuzz targets for the code that parses untrusted input.
#
# With HTTP_BUILD_FUZZERS (the `fuzz` preset), each target is a libFuzzer
# binary, and ctest runs each for HTTP_FUZZ_SECONDS. New inputs go to
# build/<preset>/fuzz/corpus/<target>/; inputs that fail are saved to
# build/<preset>/fuzz/artifacts/.
#
# Otherwise (in every test build), each target is linked with a small driver
# that replays its seed corpus, fuzz/corpus/<target>/, as a regression test.
# Copy an input that found a bug into that directory to keep it fixed.

set(HTTP_FUZZ_SECONDS 60 CACHE STRING "How long ctest runs each fuzzer, in seconds")

function(http_add_fuzz_target name)
    set(corpus "${CMAKE_CURRENT_SOURCE_DIR}/corpus/${name}")
    if(HTTP_BUILD_FUZZERS)
        add_executable(${name}_fuzz ${name}_fuzz.cpp)
        target_link_libraries(${name}_fuzz PRIVATE http::core)
        target_link_options(${name}_fuzz PRIVATE -fsanitize=fuzzer)
        http_configure_target(${name}_fuzz)

        set(work "${CMAKE_CURRENT_BINARY_DIR}/corpus/${name}")
        set(artifacts "${CMAKE_CURRENT_BINARY_DIR}/artifacts")
        file(MAKE_DIRECTORY "${work}" "${artifacts}")
        # The first corpus directory is the writable one; the seeds are only read.
        add_test(NAME fuzz_${name}
            COMMAND ${name}_fuzz
                -max_total_time=${HTTP_FUZZ_SECONDS}
                -print_final_stats=1
                -dict=${CMAKE_CURRENT_SOURCE_DIR}/http.dict
                -artifact_prefix=${artifacts}/${name}-
                "${work}" "${corpus}")
        set_tests_properties(fuzz_${name} PROPERTIES
            LABELS fuzz
            TIMEOUT 0)
    else()
        add_executable(${name}_replay ${name}_fuzz.cpp replay_main.cpp)
        target_link_libraries(${name}_replay PRIVATE http::core)
        http_configure_target(${name}_replay)
        add_test(NAME fuzz_replay_${name} COMMAND ${name}_replay "${corpus}")
        set_tests_properties(fuzz_replay_${name} PROPERTIES LABELS fuzz_replay TIMEOUT 60)
    endif()
endfunction()

http_add_fuzz_target(request_parser)
http_add_fuzz_target(url)
http_add_fuzz_target(static_files)
http_add_fuzz_target(conditional)
http_add_fuzz_target(compression)
http_add_fuzz_target(range)
if(HTTP_ENABLE_HTTP2)
    http_add_fuzz_target(hpack)
    http_add_fuzz_target(http2)
endif()

# The compression target tests the library's private gzip encoder, and
# checks its output with zlib's decoder.
find_package(ZLIB REQUIRED)
foreach(target compression_fuzz compression_replay)
    if(TARGET ${target})
        target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
        target_link_libraries(${target} PRIVATE ZLIB::ZLIB)
    endif()
endforeach()
