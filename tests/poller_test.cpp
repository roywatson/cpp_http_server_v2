#include "http/poller.hpp"
#include "http/socket.hpp"

#include <catch2/catch_test_macros.hpp>
#include <sys/socket.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <span>
#include <utility>

using http::Interest;
using http::Poller;
using http::PollEvent;
using http::Socket;

using namespace std::chrono_literals;

namespace {

/// Two connected sockets: what one writes, the other can read.
std::pair<Socket, Socket> socket_pair() {
    std::array<int, 2> fds{};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) == 0);
    return {Socket{fds[0]}, Socket{fds[1]}};
}

void send_byte(Socket& socket) {
    std::error_code ec;
    const std::array bytes{std::byte{'x'}};
    REQUIRE(socket.write_all(bytes, ec) == 1);
}

/// Waits briefly and returns the events reported.
std::span<PollEvent> poll(Poller& poller, std::span<PollEvent> events,
                          std::chrono::milliseconds timeout = 100ms) {
    return events.first(poller.wait(events, timeout));
}

} // namespace

TEST_CASE("Interest is a bit mask", "[poller]") {
    STATIC_REQUIRE((Interest::Read | Interest::Write) == Interest::ReadWrite);
    STATIC_REQUIRE(has(Interest::ReadWrite, Interest::Read));
    STATIC_REQUIRE_FALSE(has(Interest::Read, Interest::Write));
    STATIC_REQUIRE(has(Interest::Read, Interest::None));
}

TEST_CASE("Poller::wait times out when nothing is ready", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::Read, 7);

    std::array<PollEvent, 4> events{};
    const auto start = std::chrono::steady_clock::now();
    CHECK(poller.wait(events, 50ms) == 0);
    CHECK(std::chrono::steady_clock::now() - start >= 40ms);
}

TEST_CASE("Poller reports a readable descriptor with its token", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::Read, 42);
    send_byte(b);

    std::array<PollEvent, 4> events{};
    const auto ready = poll(poller, events);
    REQUIRE(ready.size() == 1);
    CHECK(ready[0].token == 42);
    CHECK(ready[0].readable);
    CHECK_FALSE(ready[0].writable);
}

TEST_CASE("Poller is level-triggered", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::Read, 1);
    send_byte(b);

    std::array<PollEvent, 4> events{};
    CHECK(poll(poller, events).size() == 1);
    CHECK(poll(poller, events).size() == 1); // Still unread, so reported again.
}

TEST_CASE("Poller::modify changes what is watched", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::None, 5);

    std::array<PollEvent, 4> events{};
    CHECK(poll(poller, events, 20ms).empty()); // Writable, but not watched.

    poller.modify(a.native_handle(), Interest::Write, 6);
    auto ready = poll(poller, events);
    REQUIRE(ready.size() == 1);
    CHECK(ready[0].token == 6);
    CHECK(ready[0].writable);

    poller.modify(a.native_handle(), Interest::Read, 6);
    CHECK(poll(poller, events, 20ms).empty()); // Nothing to read yet.
    send_byte(b);
    ready = poll(poller, events);
    REQUIRE(ready.size() == 1);
    CHECK(ready[0].readable);
}

TEST_CASE("Poller::remove stops events", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::Read, 1);
    send_byte(b);
    poller.remove(a.native_handle());

    std::array<PollEvent, 4> events{};
    CHECK(poll(poller, events, 20ms).empty());
    poller.remove(a.native_handle()); // Removing twice is harmless.
}

TEST_CASE("Poller reports a peer that closed", "[poller]") {
    Poller poller;
    auto [a, b] = socket_pair();
    poller.add(a.native_handle(), Interest::Read, 9);
    b.close();

    std::array<PollEvent, 4> events{};
    const auto ready = poll(poller, events);
    REQUIRE(ready.size() == 1);
    CHECK(ready[0].token == 9);
    CHECK((ready[0].readable || ready[0].hangup));
}

TEST_CASE("Poller doesn't report a half-close to a writer", "[poller]") {
    // A client may shut down its sending side and still read the response.
    // While the server waits to write more, that half-close must not wake
    // it: level-triggered, it would be woken on every wait, and spin.
    Poller poller;
    auto [a, b] = socket_pair();
    a.set_non_blocking(true);
    const std::array<std::byte, 4096> chunk{};
    std::error_code ec;
    while (!ec) {
        static_cast<void>(a.write_some(chunk, ec)); // Fill the send buffer.
    }
    REQUIRE(ec == std::errc::operation_would_block);
    poller.add(a.native_handle(), Interest::Write, 3);
    REQUIRE(::shutdown(b.native_handle(), SHUT_WR) == 0);

    std::array<PollEvent, 4> events{};
    CHECK(poll(poller, events, 50ms).empty());

    // A peer that is gone altogether is still reported.
    b.close();
    const auto ready = poll(poller, events);
    REQUIRE(ready.size() == 1);
    CHECK((ready[0].writable || ready[0].hangup));
}

TEST_CASE("Poller watches many descriptors at once", "[poller]") {
    constexpr int count = 50;
    Poller poller;
    std::vector<std::pair<Socket, Socket>> pairs;
    for (int i = 0; i < count; ++i) {
        pairs.push_back(socket_pair());
        poller.add(pairs.back().first.native_handle(), Interest::Read,
                   static_cast<std::uint64_t>(i));
    }
    for (int i = 0; i < count; i += 2) { // Every other one.
        send_byte(pairs[static_cast<std::size_t>(i)].second);
    }

    std::array<PollEvent, 64> events{};
    const auto ready = poll(poller, events);
    REQUIRE(ready.size() == count / 2);
    for (const PollEvent& event : ready) {
        CHECK(event.token % 2 == 0);
    }
}
