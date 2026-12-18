#include "shutdown_signals.hpp"
#include "support/http_client.hpp"

#include <catch2/catch_test_macros.hpp>

#include <csignal>
#include <latch>
#include <stdexcept>
#include <thread>

using app::ShutdownSignals;
using http::Server;
using http::test::test_config;

// These raise real signals in the test process. Each test installs the
// handlers before raising, and ShutdownSignals puts back what was there
// (Catch2's own handlers) when it goes. A second signal while one instance
// exists would _exit the process, so each test raises at most one.

namespace {

/// The handler currently installed for `signal`.
void (*current_handler(int signal))(int) {
    struct sigaction action{};
    REQUIRE(::sigaction(signal, nullptr, &action) == 0);
    return action.sa_handler;
}

http::Router empty_router() {
    return http::Router{};
}

} // namespace

TEST_CASE("ShutdownSignals stops a running server on SIGTERM", "[app][signals]") {
    Server server{test_config(), empty_router()};
    const ShutdownSignals signals{server};

    std::latch started{1};
    std::jthread runner{[&] {
        started.count_down();
        server.run();
    }};
    started.wait();
    // The signal may arrive before run() starts waiting: stop() is honoured
    // either way, so run() returns.
    REQUIRE(std::raise(SIGTERM) == 0);
    runner.join(); // A hang here fails at ctest's timeout.
}

TEST_CASE("ShutdownSignals stops a server on SIGINT before it runs", "[app][signals]") {
    Server server{test_config(http::IoModel::Events), empty_router()};
    const ShutdownSignals signals{server};
    REQUIRE(std::raise(SIGINT) == 0);
    server.run(); // Returns at once: the stop came first.
}

TEST_CASE("Only one ShutdownSignals may exist at a time", "[app][signals]") {
    Server first{test_config(), empty_router()};
    Server second{test_config(), empty_router()};
    {
        const ShutdownSignals signals{first};
        CHECK_THROWS_AS(ShutdownSignals{second}, std::logic_error);
    }
    // Once the first is gone, another may take its place.
    CHECK_NOTHROW(ShutdownSignals{second});
}

TEST_CASE("ShutdownSignals restores the previous handlers", "[app][signals]") {
    const auto previous_int = current_handler(SIGINT);
    const auto previous_term = current_handler(SIGTERM);
    {
        Server server{test_config(), empty_router()};
        const ShutdownSignals signals{server};
        CHECK(current_handler(SIGINT) != previous_int);
        CHECK(current_handler(SIGTERM) != previous_term);
    }
    CHECK(current_handler(SIGINT) == previous_int);
    CHECK(current_handler(SIGTERM) == previous_term);
}
