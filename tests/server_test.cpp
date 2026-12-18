#include "http/middleware.hpp"
#include "http/poller.hpp"
#include "http/server.hpp"
#include "http/static_files.hpp"
#include "support/gunzip.hpp"
#include "support/http_client.hpp"
#include "support/net.hpp"
#include "support/temp_dir.hpp"

#include <arpa/inet.h>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <netinet/in.h>
#include <sys/resource.h>
#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <format>
#include <latch>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

using http::AccessLogEntry;
using http::IoModel;
using http::Request;
using http::Response;
using http::Router;
using http::ServerConfig;
using http::Socket;
using http::Status;
using http::test::connect_client;
using http::test::gunzip;
using http::test::read_response;
using http::test::RunningServer;
using http::test::server_closed;
using http::test::TempDir;
using http::test::test_config;
using http::test::write_string;

using namespace std::chrono_literals;

namespace {

Router test_router() {
    Router router;
    router.get("/hello", [](const Request&) { return Response::text(Status::Ok, "hello"); });
    router.post("/echo",
                [](const Request& request) { return Response::text(Status::Ok, request.body); });
    return router;
}

constexpr std::string_view get_hello = "GET /hello HTTP/1.1\r\nHost: test\r\n\r\n";

using Clock = std::chrono::steady_clock;

/// Raises this process's soft limit on open files to at least `needed`, up
/// to the hard limit. Returns whether the limit is now high enough. Shells
/// on macOS default to 256, which a test holding hundreds of connections
/// (each a client and a server socket) would otherwise run into.
bool allow_open_files(rlim_t needed) {
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
        return false;
    }
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < needed) {
        limit.rlim_cur =
            limit.rlim_max == RLIM_INFINITY ? needed : std::min(needed, limit.rlim_max);
        if (::setrlimit(RLIMIT_NOFILE, &limit) != 0) {
            return false;
        }
    }
    return limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= needed;
}

} // namespace

// ---- Basics and keep-alive --------------------------------------------------

TEST_CASE("Server answers a request and keeps the connection open", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, get_hello);
    const auto first = read_response(client, buffer);
    CHECK(first.status == 200);
    CHECK(first.body == "hello");
    CHECK(first.headers.get("Connection") == "keep-alive");

    write_string(client, get_hello);
    CHECK(read_response(client, buffer).status == 200);
}

TEST_CASE("Server sends 100 Continue to a client waiting to send its body", "[server]") {
    // curl, for one, sends "Expect: 100-continue" with bodies over 1 KiB and
    // waits a second for the 100 before sending the body anyway.
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());

    write_string(client, "POST /echo HTTP/1.1\r\nHost: test\r\nExpect: 100-continue\r\n"
                         "Content-Length: 4\r\n\r\n");
    client.set_receive_timeout(500ms);
    constexpr std::string_view interim = "HTTP/1.1 100 Continue\r\n\r\n";
    std::string received;
    while (received.size() < interim.size()) {
        std::array<std::byte, 64> chunk{};
        std::error_code ec;
        const std::size_t n =
            client.read_some(std::span{chunk}.first(interim.size() - received.size()), ec);
        REQUIRE_FALSE(ec);
        REQUIRE(n > 0);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        received.append(reinterpret_cast<const char*>(chunk.data()), n);
    }
    CHECK(received == interim);

    write_string(client, "ping");
    std::string buffer;
    const auto response = read_response(client, buffer);
    CHECK(response.status == 200);
    CHECK(response.body == "ping");
}

TEST_CASE("Server answers pipelined requests in order", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, std::string{get_hello} +
                             "POST /echo HTTP/1.1\r\nHost: test\r\nContent-Length: 4\r\n\r\nping" +
                             std::string{get_hello});

    CHECK(read_response(client, buffer).body == "hello");
    CHECK(read_response(client, buffer).body == "ping");
    CHECK(read_response(client, buffer).body == "hello");
}

TEST_CASE("Server closes the connection when the client asks", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    SECTION("HTTP/1.1 with Connection: close") {
        write_string(client, "GET /hello HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
    }
    SECTION("HTTP/1.0 by default") {
        write_string(client, "GET /hello HTTP/1.0\r\n\r\n");
    }

    const auto response = read_response(client, buffer);
    CHECK(response.status == 200);
    CHECK(response.headers.get("Connection") == "close");
    CHECK(server_closed(client));
}

TEST_CASE("Server keeps an HTTP/1.0 connection open on request", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    for (int i = 0; i < 2; ++i) {
        write_string(client, "GET /hello HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
        const auto response = read_response(client, buffer);
        CHECK(response.status == 200);
        CHECK(response.headers.get("Connection") == "keep-alive");
    }
}

TEST_CASE("Server closes a connection after its request limit", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    ServerConfig config = test_config(io);
    config.max_requests_per_connection = 2;
    RunningServer server{std::move(config), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, get_hello);
    CHECK(read_response(client, buffer).headers.get("Connection") == "keep-alive");
    write_string(client, get_hello);
    CHECK(read_response(client, buffer).headers.get("Connection") == "close");
    CHECK(server_closed(client));
}

TEST_CASE("Server answers HEAD without a body", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "HEAD /hello HTTP/1.1\r\nHost: test\r\n\r\n");
    const auto head = read_response(client, buffer, true);
    CHECK(head.status == 200);
    CHECK(head.headers.get("Content-Length") == "5");
    CHECK(head.body.empty());

    // If a body had been sent, it would be read as the start of this response.
    write_string(client, get_hello);
    CHECK(read_response(client, buffer).body == "hello");
}

TEST_CASE("Server revalidates a static file with 304 and keeps the connection usable",
          "[server][conditional]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TempDir site;
    site.write("style.css", "body { color: teal }");
    Router router;
    router.get("/{path...}", http::StaticFiles{site.path()});
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /style.css HTTP/1.1\r\nHost: test\r\n\r\n");
    const auto full = read_response(client, buffer);
    REQUIRE(full.status == 200);
    const std::string etag{full.headers.get("ETag").value_or("")};
    REQUIRE_FALSE(etag.empty());

    // Pipelined: if the 304 carried a body or a Content-Length, the next
    // response would be misread.
    write_string(client, "GET /style.css HTTP/1.1\r\nHost: test\r\nIf-None-Match: " + etag +
                             "\r\n\r\nGET /style.css HTTP/1.1\r\nHost: test\r\n\r\n");
    const auto revalidated = read_response(client, buffer);
    CHECK(revalidated.status == 304);
    CHECK(revalidated.headers.get("ETag") == etag);
    CHECK_FALSE(revalidated.headers.contains("Content-Length"));
    CHECK(revalidated.body.empty());
    CHECK(read_response(client, buffer).body == "body { color: teal }");
}

TEST_CASE("Server runs middleware and answers a CORS preflight", "[server][middleware]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    Router router = test_router();
    router.use(http::server_timing());
    router.use(http::cors({.allowed_origins = {"https://app.example"},
                           .allowed_methods = {http::Method::Post},
                           .allowed_headers = {"Content-Type"}}));
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    // A preflight, then the request it clears, pipelined: the 204 has no
    // body, so the second response must be read correctly after it.
    write_string(client, "OPTIONS /echo HTTP/1.1\r\nHost: test\r\n"
                         "Origin: https://app.example\r\n"
                         "Access-Control-Request-Method: POST\r\n"
                         "Access-Control-Request-Headers: content-type\r\n\r\n"
                         "POST /echo HTTP/1.1\r\nHost: test\r\nOrigin: https://app.example\r\n"
                         "Content-Type: application/json\r\nContent-Length: 2\r\n\r\n{}");
    const auto preflight = read_response(client, buffer);
    CHECK(preflight.status == 204);
    CHECK(preflight.headers.get("Access-Control-Allow-Methods") == "POST");
    CHECK(preflight.headers.contains("Server-Timing"));

    const auto response = read_response(client, buffer);
    CHECK(response.status == 200);
    CHECK(response.body == "{}");
    CHECK(response.headers.get("Access-Control-Allow-Origin") == "https://app.example");
    CHECK(response.headers.contains("Server-Timing"));
}

// ---- Chunked transfer coding ------------------------------------------------

namespace {

/// A router with streamed responses: /stream sends three lines, /broken
/// fails after its first piece.
Router streaming_router() {
    Router router = test_router();
    router.get("/stream", [](const Request&) {
        return Response::streaming(Status::Ok, "text/plain", [line = 0]() mutable {
            return ++line <= 3 ? std::optional{std::format("line {}\n", line)} : std::nullopt;
        });
    });
    // The same three lines with their size declared, and two streams that
    // break their declared size.
    const auto three_lines = [](std::optional<std::uint64_t> size) {
        return Response::streaming(
            Status::Ok, "text/plain",
            [line = 0]() mutable {
                return ++line <= 3 ? std::optional{std::format("line {}\n", line)} : std::nullopt;
            },
            size);
    };
    router.get("/sized", [three_lines](const Request&) { return three_lines(21); });
    router.get("/short", [three_lines](const Request&) { return three_lines(30); });
    router.get("/long", [three_lines](const Request&) { return three_lines(10); });
    router.get("/broken", [](const Request&) {
        return Response::streaming(Status::Ok, "text/plain",
                                   [sent = false]() mutable -> std::optional<std::string> {
                                       if (std::exchange(sent, true)) {
                                           throw std::runtime_error("generator failed");
                                       }
                                       return "partial";
                                   });
    });
    return router;
}

/// Everything the server sends until it closes the connection.
std::string read_until_closed(Socket& client) {
    std::string received;
    std::array<std::byte, 4096> chunk{};
    for (;;) {
        std::error_code ec;
        const std::size_t n = client.read_some(chunk, ec);
        if (ec || n == 0) {
            return received;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        received.append(reinterpret_cast<const char*>(chunk.data()), n);
    }
}

} // namespace

TEST_CASE("Server streams a response chunked and keeps the connection", "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), streaming_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /stream HTTP/1.1\r\nHost: test\r\n\r\n" + std::string{get_hello});
    const auto streamed = read_response(client, buffer);
    CHECK(streamed.status == 200);
    CHECK(streamed.headers.get("Transfer-Encoding") == "chunked");
    CHECK_FALSE(streamed.headers.contains("Content-Length"));
    CHECK(streamed.body == "line 1\nline 2\nline 3\n");
    CHECK(streamed.chunks == 3);
    CHECK(read_response(client, buffer).body == "hello"); // Framing intact.
}

TEST_CASE("Server answers HEAD for a streamed response without running it", "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), streaming_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "HEAD /stream HTTP/1.1\r\nHost: test\r\n\r\n" + std::string{get_hello});
    const auto head = read_response(client, buffer, true);
    CHECK(head.headers.get("Transfer-Encoding") == "chunked");
    CHECK(read_response(client, buffer).body == "hello");
}

TEST_CASE("Server ends a streamed response to HTTP/1.0 by closing", "[server][chunked]") {
    // HTTP/1.0 has no chunked coding: the body runs to the end of the connection.
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), streaming_router()};
    Socket client = connect_client(server.port());

    write_string(client, "GET /stream HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
    const std::string received = read_until_closed(client);
    const auto head_end = received.find("\r\n\r\n");
    REQUIRE(head_end != std::string::npos);
    const std::string head = received.substr(0, head_end);
    CHECK_THAT(head, Catch::Matchers::ContainsSubstring("Connection: close"));
    CHECK_THAT(head, !Catch::Matchers::ContainsSubstring("Transfer-Encoding"));
    CHECK_THAT(head, !Catch::Matchers::ContainsSubstring("Content-Length"));
    CHECK(received.substr(head_end + 4) == "line 1\nline 2\nline 3\n");
}

TEST_CASE("Server sends a streamed response of known size with Content-Length",
          "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), streaming_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /sized HTTP/1.1\r\nHost: test\r\n\r\n"
                         "HEAD /sized HTTP/1.1\r\nHost: test\r\n\r\n" +
                             std::string{get_hello});
    const auto sized = read_response(client, buffer);
    CHECK(sized.headers.get("Content-Length") == "21");
    CHECK_FALSE(sized.headers.contains("Transfer-Encoding"));
    CHECK(sized.body == "line 1\nline 2\nline 3\n");
    // HEAD reports the length, which a chunked stream can't.
    CHECK(read_response(client, buffer, true).headers.get("Content-Length") == "21");
    CHECK(read_response(client, buffer).body == "hello"); // Framing intact.

    SECTION("an HTTP/1.0 client keeps its connection") {
        write_string(client, "GET /sized HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
        const auto old = read_response(client, buffer);
        CHECK(old.headers.get("Connection") == "keep-alive");
        CHECK(old.body == "line 1\nline 2\nline 3\n");
        write_string(client, get_hello);
        CHECK(read_response(client, buffer).body == "hello");
    }
}

TEST_CASE("Server abandons a streamed response that breaks its declared size",
          "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    const std::string path = GENERATE("/short", "/long");
    CAPTURE(io, path);
    std::atomic<int> errors{0};
    ServerConfig config = test_config(io);
    config.on_error = [&errors](std::string_view) {
        ++errors;
    };
    RunningServer server{std::move(config), streaming_router()};
    Socket client = connect_client(server.port());

    write_string(client, "GET " + path + " HTTP/1.1\r\nHost: test\r\n\r\n");
    // Fewer bytes than the Content-Length, then the end of the connection:
    // the client can tell the body is incomplete.
    const std::string received = read_until_closed(client);
    const auto head_end = received.find("\r\n\r\n");
    REQUIRE(head_end != std::string::npos);
    const std::size_t declared = path == "/short" ? 30 : 10;
    CHECK_THAT(received.substr(0, head_end),
               Catch::Matchers::ContainsSubstring(std::format("Content-Length: {}", declared)));
    CHECK(received.size() - (head_end + 4) < declared);
    server.stop();
    CHECK(errors == 1);
}

TEST_CASE("Server streams a large static file, plain and gzipped", "[server][static]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TempDir dir;
    std::string text;
    for (int i = 0; text.size() < std::size_t{1024} * 1024; ++i) {
        text += std::format("Line {} of a large text file.\n", i);
    }
    dir.write("www/big.txt", text);
    Router router;
    router.use(http::compression());
    router.get("/{path...}", http::StaticFiles{dir.path() / "www"});
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /big.txt HTTP/1.1\r\nHost: test\r\n\r\n"
                         "GET /big.txt HTTP/1.1\r\nHost: test\r\nAccept-Encoding: gzip\r\n\r\n");
    const auto plain = read_response(client, buffer);
    CHECK(plain.headers.get("Content-Length") == std::to_string(text.size()));
    CHECK(plain.body == text);

    // Compressed as it streams, so its size isn't known: sent chunked.
    const auto gzipped = read_response(client, buffer);
    CHECK(gzipped.headers.get("Content-Encoding") == "gzip");
    CHECK(gzipped.headers.get("Transfer-Encoding") == "chunked");
    CHECK(gunzip(gzipped.body) == text);
}

TEST_CASE("Server serves byte ranges of a static file", "[server][static][range]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TempDir dir;
    std::string text;
    for (int i = 0; text.size() < std::size_t{1024} * 1024; ++i) {
        text += std::format("Line {} of a large text file.\n", i);
    }
    dir.write("www/big.txt", text);
    Router router;
    router.use(http::compression());
    router.get("/{path...}", http::StaticFiles{dir.path() / "www"});
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    // A resumed download: the rest of the file from byte 500000, streamed.
    // Then a small part, and a range past the end, on the same connection.
    write_string(client, "GET /big.txt HTTP/1.1\r\nHost: test\r\nRange: bytes=500000-\r\n"
                         "Accept-Encoding: gzip\r\n\r\n"
                         "GET /big.txt HTTP/1.1\r\nHost: test\r\nRange: bytes=-10\r\n\r\n"
                         "GET /big.txt HTTP/1.1\r\nHost: test\r\nRange: bytes=99999999-\r\n\r\n");
    const auto rest = read_response(client, buffer);
    CHECK(rest.status == 206);
    CHECK(rest.headers.get("Content-Range") ==
          std::format("bytes 500000-{}/{}", text.size() - 1, text.size()));
    CHECK_FALSE(rest.headers.contains("Content-Encoding")); // Never gzipped.
    CHECK(rest.headers.get("Content-Length") == std::to_string(text.size() - 500000));
    CHECK(rest.body == text.substr(500000));

    const auto tail = read_response(client, buffer);
    CHECK(tail.status == 206);
    CHECK(tail.body == text.substr(text.size() - 10));

    const auto past = read_response(client, buffer);
    CHECK(past.status == 416);
    CHECK(past.headers.get("Content-Range") == std::format("bytes */{}", text.size()));
}

TEST_CASE("Server abandons a streamed response whose generator throws", "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    std::atomic<int> errors{0};
    ServerConfig config = test_config(io);
    config.on_error = [&errors](std::string_view) {
        ++errors;
    };
    RunningServer server{std::move(config), streaming_router()};
    Socket client = connect_client(server.port());

    write_string(client, "GET /broken HTTP/1.1\r\nHost: test\r\n\r\n");
    // The first chunk arrives, but never the last chunk: the client can tell
    // the body is incomplete.
    const std::string received = read_until_closed(client);
    CHECK_THAT(received, Catch::Matchers::ContainsSubstring("7\r\npartial\r\n"));
    CHECK_THAT(received, !Catch::Matchers::EndsWith("0\r\n\r\n"));
    server.stop();
    CHECK(errors == 1);
}

TEST_CASE("Server sends gzipped bodies, whole and streamed", "[server][compression]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    std::string page;
    for (int i = 0; i < 500; ++i) {
        page += std::format("<p>Paragraph {}.</p>\n", i);
    }
    Router router = streaming_router();
    router.use(http::compression());
    router.get("/page", [&page](const Request&) { return Response::html(Status::Ok, page); });
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /page HTTP/1.1\r\nHost: test\r\nAccept-Encoding: gzip\r\n\r\n"
                         "GET /stream HTTP/1.1\r\nHost: test\r\nAccept-Encoding: gzip\r\n\r\n"
                         "HEAD /page HTTP/1.1\r\nHost: test\r\nAccept-Encoding: gzip\r\n\r\n" +
                             std::string{get_hello});

    const auto whole = read_response(client, buffer);
    CHECK(whole.headers.get("Content-Encoding") == "gzip");
    CHECK(whole.headers.get("Content-Length") == std::to_string(whole.body.size()));
    CHECK(gunzip(whole.body) == page);

    const auto streamed = read_response(client, buffer);
    CHECK(streamed.headers.get("Content-Encoding") == "gzip");
    CHECK(streamed.headers.get("Transfer-Encoding") == "chunked");
    CHECK(gunzip(streamed.body) == "line 1\nline 2\nline 3\n");

    // HEAD gets the GET's headers, Content-Length included.
    const auto head = read_response(client, buffer, true);
    CHECK(head.headers.get("Content-Encoding") == "gzip");
    CHECK(head.headers.get("Content-Length") == whole.headers.get("Content-Length"));

    CHECK(read_response(client, buffer).body == "hello"); // Framing intact.
}

TEST_CASE("Server accepts a chunked request body", "[server][chunked]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n"
                         "5\r\nhello\r\n");
    write_string(client, "6\r\n world\r\n0\r\n\r\n" + std::string{get_hello});
    CHECK(read_response(client, buffer).body == "hello world");
    CHECK(read_response(client, buffer).body == "hello");

    // Malformed framing ends the connection after a 400.
    write_string(client, "POST /echo HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n"
                         "5\r\nhello\n");
    CHECK(read_response(client, buffer).status == 400);
    CHECK(server_closed(client));
}

TEST_CASE("Server answers a malformed request with 400 and closes", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /hello HTTP/1.1\r\nBad Header\r\n\r\n");
    const auto response = read_response(client, buffer);
    CHECK(response.status == 400);
    CHECK(response.headers.get("Connection") == "close");
    CHECK(server_closed(client));
}

// ---- Timeouts ---------------------------------------------------------------

TEST_CASE("Server closes an idle connection silently", "[server][timeouts]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    ServerConfig config = test_config(io);
    config.timeouts.idle = 100ms;
    RunningServer server{std::move(config), test_router()};
    Socket client = connect_client(server.port());

    const auto start = Clock::now();
    CHECK(server_closed(client));
    CHECK(Clock::now() - start < 2s);
}

TEST_CASE("Server answers 408 when a request takes too long to arrive", "[server][timeouts]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    ServerConfig config = test_config(io);
    config.timeouts.request = 200ms;
    RunningServer server{std::move(config), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    SECTION("an incomplete request") {
        write_string(client, "GET /hello HTTP/1.1\r\n");
    }

    SECTION("a slow drip of headers, each arriving well within the deadline") {
        write_string(client, "GET /hello HTTP/1.1\r\nHost: test\r\n");
        const auto give_up = Clock::now() + 2s;
        while (Clock::now() < give_up) {
            std::error_code ec;
            client.write_all(http::test::as_bytes("X-Drip: 1\r\n"), ec);
            if (ec) {
                break; // The server has closed its side.
            }
            std::this_thread::sleep_for(20ms);
        }
    }

    const auto response = read_response(client, buffer);
    CHECK(response.status == 408);
    CHECK(server_closed(client));
}

// ---- Concurrency and load ---------------------------------------------------

TEST_CASE("Server handles more concurrent clients than workers", "[server][concurrency]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    // Twice as many clients as workers, so load shedding (Connection: close
    // while others wait) kicks in. Like a real client, each reconnects when
    // the server closes the connection.
    RunningServer server{test_config(io), test_router()};

    constexpr int clients = 8;
    constexpr int requests_per_client = 50;
    std::atomic<int> ok{0};
    std::atomic<int> failed{0};
    {
        std::vector<std::jthread> threads;
        threads.reserve(clients);
        for (int c = 0; c < clients; ++c) {
            threads.emplace_back([&] {
                try {
                    Socket client = connect_client(server.port());
                    std::string buffer;
                    for (int r = 0; r < requests_per_client; ++r) {
                        write_string(client, get_hello);
                        const auto response = read_response(client, buffer);
                        (response.status == 200 && response.body == "hello" ? ok : failed)
                            .fetch_add(1);
                        if (response.headers.get("Connection") == "close") {
                            client = connect_client(server.port());
                            buffer.clear();
                        }
                    }
                } catch (const std::exception&) {
                    failed.fetch_add(1);
                }
            });
        }
    }

    CHECK(failed.load() == 0);
    CHECK(ok.load() == clients * requests_per_client);
}

namespace {

/// A router whose /block handler waits until released, to keep a worker busy.
///
/// Declare an Unblocker after the server: if a check fails before the test
/// calls unblock(), the handler is released anyway, so the server's
/// destructor isn't left waiting for it and the test fails instead of
/// hanging until ctest's timeout.
struct BlockingRouter {
    std::latch handler_started{1};
    std::latch release{1};

    /// Releases the handler. Safe to call more than once, from the test thread.
    void unblock() {
        if (!release.try_wait()) {
            release.count_down();
        }
    }

    class Unblocker {
    public:
        explicit Unblocker(BlockingRouter& router)
            : router_{router} {}

        Unblocker(const Unblocker&) = delete;
        Unblocker& operator=(const Unblocker&) = delete;
        Unblocker(Unblocker&&) = delete;
        Unblocker& operator=(Unblocker&&) = delete;

        ~Unblocker() { router_.unblock(); }

    private:
        BlockingRouter& router_;
    };

    Router make() {
        Router router = test_router();
        router.get("/block", [this](const Request&) {
            handler_started.count_down();
            release.wait();
            return Response::text(Status::Ok, "unblocked");
        });
        return router;
    }
};

} // namespace

TEST_CASE("Server answers 503 when every worker is busy and the queue is full",
          "[server][concurrency][threads]") {
    ServerConfig config = test_config();
    config.threads = 1;
    config.queue_capacity = 1;
    BlockingRouter blocking;
    RunningServer server{std::move(config), blocking.make()};
    const BlockingRouter::Unblocker unblocker{blocking};

    // A occupies the only worker inside a handler.
    Socket a = connect_client(server.port());
    write_string(a, "GET /block HTTP/1.1\r\nHost: test\r\n\r\n");
    blocking.handler_started.wait();

    // B is accepted and queued; C finds the queue full.
    Socket b = connect_client(server.port());
    write_string(b, get_hello);
    Socket c = connect_client(server.port());
    write_string(c, get_hello);
    // Read only after the server is done with C. Had it closed the socket
    // with C's request unread, the kernel would have reset the connection,
    // destroying the 503 before C could read it.
    std::this_thread::sleep_for(100ms);
    std::string c_buffer;
    const auto rejected = read_response(c, c_buffer);
    CHECK(rejected.status == 503);
    CHECK(rejected.headers.get("Retry-After") == "1");

    // Many rejected clients in a row, reading at once as a load generator
    // does: each must get its 503, not a reset.
    for (int i = 0; i < 200; ++i) {
        Socket extra = connect_client(server.port());
        write_string(extra, get_hello);
        std::string buffer;
        REQUIRE(read_response(extra, buffer).status == 503);
    }

    // Once A's handler returns, the worker moves on to B.
    blocking.unblock();
    std::string a_buffer;
    CHECK(read_response(a, a_buffer).status == 200);
    std::string b_buffer;
    CHECK(read_response(b, b_buffer).status == 200);
}

TEST_CASE("A failing access log hook doesn't stop the server", "[server][threads]") {
    // The hook runs on the accept thread for a connection turned away; an
    // exception there used to end run().
    std::atomic<int> hook_failures{0};
    ServerConfig config = test_config();
    config.threads = 1;
    config.queue_capacity = 1;
    config.on_access = [](const AccessLogEntry& entry) {
        if (entry.status == Status::ServiceUnavailable) {
            throw std::runtime_error("log full");
        }
    };
    config.on_error = [&](std::string_view message) {
        if (message.starts_with("access log failed")) {
            ++hook_failures;
        }
    };
    BlockingRouter blocking;
    RunningServer server{std::move(config), blocking.make()};
    const BlockingRouter::Unblocker unblocker{blocking};

    Socket a = connect_client(server.port());
    write_string(a, "GET /block HTTP/1.1\r\nHost: test\r\n\r\n");
    blocking.handler_started.wait();
    Socket b = connect_client(server.port());
    write_string(b, get_hello);
    Socket c = connect_client(server.port()); // Turned away.
    write_string(c, get_hello);
    std::this_thread::sleep_for(100ms);
    std::string c_buffer;
    CHECK(read_response(c, c_buffer).status == 503);
    CHECK(hook_failures.load() >= 1);

    blocking.unblock();
    std::string a_buffer;
    CHECK(read_response(a, a_buffer).status == 200);
    std::string b_buffer;
    CHECK(read_response(b, b_buffer).status == 200);
    Socket d = connect_client(server.port());
    write_string(d, get_hello);
    std::string d_buffer;
    CHECK(read_response(d, d_buffer).status == 200);
}

TEST_CASE("Server pauses accepting while out of descriptors, rather than spin",
          "[server][limits]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    std::atomic<int> accept_failures{0};
    ServerConfig config = test_config(io);
    config.on_error = [&](std::string_view message) {
        if (message.starts_with("accept failed")) {
            ++accept_failures;
        }
    };
    RunningServer server{std::move(config), test_router()};
    // One request first, so every thread the server runs is set up. The
    // connection stays open, so its descriptors aren't freed during the test.
    Socket warm_up = connect_client(server.port());
    write_string(warm_up, get_hello);
    std::string warm_up_buffer;
    REQUIRE(read_response(warm_up, warm_up_buffer).status == 200);

    // The client's socket is made now, and connects once the server can't
    // take another descriptor. Linux leaves the connection in the backlog,
    // so the listener stays readable and every accept() fails again: the
    // spin this test is for. macOS drops a connection whose accept() fails.
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    Socket client{fd};
    // Every descriptor below the lowest free one is in use, so with the
    // limit there, accept() fails with EMFILE.
    const int lowest_free = ::dup(STDERR_FILENO);
    REQUIRE(lowest_free >= 0);
    ::close(lowest_free);
    rlimit saved{};
    REQUIRE(::getrlimit(RLIMIT_NOFILE, &saved) == 0);
    rlimit low = saved;
    low.rlim_cur = static_cast<rlim_t>(lowest_free);
    if (::setrlimit(RLIMIT_NOFILE, &low) != 0) {
        SKIP("can't lower the open-file limit");
    }
    {
        struct Restore {
            rlimit limit;

            explicit Restore(rlimit saved_limit)
                : limit{saved_limit} {}

            Restore(const Restore&) = delete;
            Restore& operator=(const Restore&) = delete;
            Restore(Restore&&) = delete;
            Restore& operator=(Restore&&) = delete;

            ~Restore() { ::setrlimit(RLIMIT_NOFILE, &limit); }
        } const restore{saved};

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(server.port());
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): the sockets API
        const auto* generic = reinterpret_cast<const sockaddr*>(&address);
        REQUIRE(::connect(fd, generic, sizeof address) == 0);
        std::this_thread::sleep_for(500ms);
    }
    // Spinning, each accepting thread failed thousands of times; pausing
    // 100 ms after each failure, a few times.
    CHECK(accept_failures.load() > 0);
    CHECK(accept_failures.load() <= 30);

    // With descriptors to spare again, the server accepts again.
    Socket later = connect_client(server.port());
    write_string(later, get_hello);
    std::string buffer;
    CHECK(read_response(later, buffer).status == 200);
}

TEST_CASE("Server refuses keep-alive while connections are waiting for a worker",
          "[server][concurrency][threads]") {
    ServerConfig config = test_config();
    config.threads = 1;
    BlockingRouter blocking;
    RunningServer server{std::move(config), blocking.make()};
    const BlockingRouter::Unblocker unblocker{blocking};

    Socket a = connect_client(server.port());
    write_string(a, "GET /block HTTP/1.1\r\nHost: test\r\n\r\n");
    blocking.handler_started.wait();

    Socket b = connect_client(server.port());
    write_string(b, get_hello);
    // Give the accept loop time to queue B before A's response is sent.
    std::this_thread::sleep_for(100ms);
    blocking.unblock();

    std::string a_buffer;
    const auto a_response = read_response(a, a_buffer);
    CHECK(a_response.status == 200);
    CHECK(a_response.headers.get("Connection") == "close");

    std::string b_buffer;
    CHECK(read_response(b, b_buffer).status == 200);
}

TEST_CASE("Server gives up an idle connection when others are waiting",
          "[server][concurrency][threads]") {
    ServerConfig config = test_config();
    config.threads = 1;
    config.timeouts.idle = 30s; // Far longer than the test should take.
    RunningServer server{std::move(config), test_router()};

    // A is served and then sits idle, holding the only worker.
    Socket a = connect_client(server.port());
    std::string a_buffer;
    write_string(a, get_hello);
    REQUIRE(read_response(a, a_buffer).headers.get("Connection") == "keep-alive");

    // B must not wait for A's idle timeout.
    const auto start = Clock::now();
    Socket b = connect_client(server.port());
    std::string b_buffer;
    write_string(b, get_hello);
    CHECK(read_response(b, b_buffer).status == 200);
    CHECK(Clock::now() - start < 2s);
    CHECK(server_closed(a));
}

// ---- Event loop ---------------------------------------------------------------

TEST_CASE("Event loop serves new clients while many idle connections are open",
          "[server][events]") {
    // Far more open connections than the thread pool's workers could hold.
    constexpr int idle_count = 200;
    // A client and a server socket per connection, plus some to spare.
    REQUIRE(allow_open_files((2 * idle_count) + 100));
    RunningServer server{test_config(IoModel::Events), test_router()};

    // Each is served once, then left open and idle. (One at a time: opening
    // them all first would test the listen backlog instead.)
    std::vector<Socket> idle;
    idle.reserve(idle_count);
    for (int i = 0; i < idle_count; ++i) {
        Socket& socket = idle.emplace_back(connect_client(server.port()));
        std::string buffer;
        write_string(socket, get_hello);
        REQUIRE(read_response(socket, buffer).headers.get("Connection") == "keep-alive");
    }

    const auto start = Clock::now();
    Socket client = connect_client(server.port());
    std::string buffer;
    write_string(client, get_hello);
    CHECK(read_response(client, buffer).status == 200);
    CHECK(Clock::now() - start < 1s);
}

TEST_CASE("Event loops share the listener and serve connections in parallel", "[server][events]") {
    // Each request is handled by a handler that blocks until every loop has
    // a request in hand. A blocked loop can neither accept nor handle
    // anything else, so this only finishes if each connection is accepted
    // by a different, free loop.
    constexpr std::size_t loops = 4;

    struct Arrivals {
        std::mutex mutex;
        std::condition_variable changed;
        std::vector<std::thread::id> threads;

        // Waits until `count` requests have arrived; false on timeout.
        bool wait_for(std::size_t count, std::unique_lock<std::mutex>& lock) {
            return changed.wait_for(lock, 5s, [&] { return threads.size() >= count; });
        }
    } arrivals;

    Router router;
    router.get("/block", [&arrivals](const Request&) {
        std::unique_lock lock{arrivals.mutex};
        arrivals.threads.push_back(std::this_thread::get_id());
        arrivals.changed.notify_all();
        const bool all = arrivals.wait_for(loops, lock);
        return Response::text(all ? Status::Ok : Status::InternalServerError, "done");
    });

    ServerConfig config = test_config(IoModel::Events);
    config.loops = loops;
    RunningServer server{std::move(config), std::move(router)};

    // One connection at a time, each once the previous one's handler is
    // running (and so blocking its loop).
    std::vector<Socket> clients;
    for (std::size_t i = 0; i < loops; ++i) {
        Socket& client = clients.emplace_back(connect_client(server.port()));
        write_string(client, "GET /block HTTP/1.1\r\nHost: test\r\n\r\n");
        std::unique_lock lock{arrivals.mutex};
        REQUIRE(arrivals.wait_for(i + 1, lock));
    }

    for (Socket& client : clients) {
        std::string buffer;
        CHECK(read_response(client, buffer).status == 200);
    }
    const std::scoped_lock lock{arrivals.mutex};
    std::vector<std::thread::id> threads = arrivals.threads;
    std::ranges::sort(threads);
    CHECK(std::ranges::unique(threads).begin() == threads.end()); // All different.
}

TEST_CASE("Where kqueue would wake every loop, connections go to the loops in turn",
          "[server][events]") {
    if constexpr (http::Poller::shared_wakes_one) {
        SKIP("epoll wakes one loop per connection, so the loops share the listener");
    }
    // One thread accepts and deals each connection to the next loop, so 8
    // connections, one after the other, land twice on each of 4 loops.
    constexpr std::size_t loops = 4;
    std::mutex mutex;
    std::map<std::thread::id, int> served_by;
    Router router;
    router.get("/thread", [&](const Request&) {
        const std::scoped_lock lock{mutex};
        ++served_by[std::this_thread::get_id()];
        return Response::text(Status::Ok, "ok");
    });
    ServerConfig config = test_config(IoModel::Events);
    config.loops = loops;
    RunningServer server{std::move(config), std::move(router)};

    for (std::size_t i = 0; i < 2 * loops; ++i) {
        Socket client = connect_client(server.port());
        write_string(client, "GET /thread HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
        std::string buffer;
        REQUIRE(read_response(client, buffer).status == 200);
    }
    const std::scoped_lock lock{mutex};
    CHECK(served_by.size() == loops);
    for (const auto& [thread, count] : served_by) {
        CHECK(count == 2);
    }
}

TEST_CASE("Event loop answers 503 beyond max_connections", "[server][events]") {
    ServerConfig config = test_config(IoModel::Events);
    config.max_connections = 2;
    RunningServer server{std::move(config), test_router()};

    std::vector<Socket> open;
    for (int i = 0; i < 2; ++i) {
        open.push_back(connect_client(server.port()));
        std::string buffer;
        write_string(open.back(), get_hello);
        REQUIRE(read_response(open.back(), buffer).status == 200);
    }

    Socket rejected = connect_client(server.port());
    write_string(rejected, get_hello);
    // Read only after the server is done with it. Had it closed the socket
    // with the request unread, the kernel would have reset the connection,
    // destroying the 503 before it could be read.
    std::this_thread::sleep_for(100ms);
    std::string buffer;
    const auto response = read_response(rejected, buffer);
    CHECK(response.status == 503);
    CHECK(response.headers.get("Retry-After") == "1");
}

TEST_CASE("Event loop finishes a large response to a slow reader without blocking others",
          "[server][events]") {
    // Much larger than a socket send buffer, so the loop must wait for the
    // client to read and resume writing later.
    const std::string big(std::size_t{8} * 1024 * 1024, 'x');
    Router router = test_router();
    router.get("/big", [&](const Request&) { return Response::text(Status::Ok, big); });
    RunningServer server{test_config(IoModel::Events), std::move(router)};

    Socket slow = connect_client(server.port());
    write_string(slow, "GET /big HTTP/1.1\r\nHost: test\r\n\r\n");
    std::this_thread::sleep_for(100ms); // The loop is now waiting for `slow` to read.

    // Meanwhile another client is served at once.
    Socket other = connect_client(server.port());
    std::string other_buffer;
    write_string(other, get_hello);
    CHECK(read_response(other, other_buffer).status == 200);

    std::string slow_buffer;
    const auto response = read_response(slow, slow_buffer);
    CHECK(response.status == 200);
    CHECK(response.body.size() == big.size());
}

TEST_CASE("Event loop serves a long run of pipelined requests on one connection",
          "[server][events]") {
    // Each request can be handled without the connection ever waiting, so
    // this checks that the loop doesn't build up stack (or starve others)
    // across a long synchronous run.
#if defined(__SANITIZE_ADDRESS__) && !defined(__clang__)
    // GCC's ASan makes every request here cost about 10 ms, in either I/O
    // model (it is the fake stack that detect_stack_use_after_return uses).
    SKIP("Too slow under GCC's AddressSanitizer");
#endif
    constexpr int count = 20'000;
    ServerConfig config = test_config(IoModel::Events);
    config.max_requests_per_connection = count + 1;
    RunningServer server{std::move(config), test_router()};
    Socket client = connect_client(server.port());

    std::string requests;
    for (int i = 0; i < count; ++i) {
        requests += get_hello;
    }
    // Write from another thread: the server stops reading while its
    // responses wait to be read, so writing everything first would deadlock.
    const std::jthread writer{[&] { write_string(client, requests); }};

    std::string buffer;
    int ok = 0;
    for (int i = 0; i < count; ++i) {
        ok += read_response(client, buffer).status == 200 ? 1 : 0;
    }
    CHECK(ok == count);
}

// ---- Shutdown ---------------------------------------------------------------

TEST_CASE("Server refuses connections once run() has returned", "[server][shutdown]") {
    // Found by the stress tests: the listening socket stayed open until the
    // Server was destroyed, so a client that connected after stop() waited
    // in the backlog until its own timeout.
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    const std::uint16_t port = server.port();
    server.stop();

    CHECK_THROWS_AS(http::test::connect_loopback(port), std::system_error);
}

TEST_CASE("Server::stop closes idle connections promptly", "[server][shutdown]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    ServerConfig config = test_config(io);
    config.timeouts.idle = 30s; // Far longer than the test should take.
    RunningServer server{std::move(config), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;
    write_string(client, get_hello);
    REQUIRE(read_response(client, buffer).status == 200);

    const auto start = Clock::now();
    server.stop();
    CHECK(Clock::now() - start < 2s);
    CHECK(server_closed(client));
}

TEST_CASE("Server::stop lets an in-flight request finish", "[server][shutdown]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    std::latch handler_started{1};
    std::latch stop_called{1};
    Router router;
    router.get("/slow", [&](const Request&) {
        handler_started.count_down();
        stop_called.wait();
        return Response::text(Status::Ok, "finished");
    });
    RunningServer server{test_config(io), std::move(router)};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /slow HTTP/1.1\r\nHost: test\r\n\r\n");
    handler_started.wait();
    const std::jthread stopper{[&] { server.stop(); }};
    std::this_thread::sleep_for(50ms); // Let stop() begin before the handler returns.
    stop_called.count_down();

    const auto response = read_response(client, buffer);
    CHECK(response.status == 200);
    CHECK(response.body == "finished");
    CHECK(response.headers.get("Connection") == "close");
}

TEST_CASE("Server::stop lets a partly received request arrive and be answered",
          "[server][shutdown]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    RunningServer server{test_config(io), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;

    write_string(client, "GET /hello HTTP/1.1\r\n");
    std::this_thread::sleep_for(50ms); // Let the worker start the request.
    const std::jthread stopper{[&] { server.stop(); }};
    std::this_thread::sleep_for(100ms); // Well past the idle connections' 50 ms check.
    write_string(client, "Host: test\r\n\r\n");

    const auto response = read_response(client, buffer);
    CHECK(response.status == 200);
    CHECK(response.headers.get("Connection") == "close");
}

// ---- Hooks ------------------------------------------------------------------

TEST_CASE("Server reports each response to the access log hook", "[server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    std::mutex mutex;
    std::vector<std::string> lines;
    ServerConfig config = test_config(io);
    config.on_access = [&](const AccessLogEntry& entry) {
        const std::scoped_lock lock{mutex};
        lines.push_back(std::string{entry.method} + " " + std::string{entry.target} + " " +
                        std::to_string(http::code(entry.status)) + " " +
                        std::to_string(entry.bytes_sent > 0));
    };
    {
        RunningServer server{std::move(config), test_router()};
        Socket client = connect_client(server.port());
        std::string buffer;
        write_string(client, "GET /missing HTTP/1.1\r\nHost: test\r\nConnection: close\r\n\r\n");
        static_cast<void>(read_response(client, buffer));
        REQUIRE(server_closed(client));
    }

    const std::scoped_lock lock{mutex};
    REQUIRE(lines.size() == 1);
    CHECK(lines.front() == "GET /missing 404 1");
}

#if !HTTP_ENABLE_HTTP2
// A build without HTTP/2 (HTTP_ENABLE_HTTP2=OFF).

TEST_CASE("Server without HTTP/2 built in refuses to be asked for it", "[server]") {
    CHECK_FALSE(ServerConfig{}.http2);
    ServerConfig config = test_config(IoModel::Events);
    config.http2 = true;
    CHECK_THROWS_AS((http::Server{std::move(config), test_router()}), std::invalid_argument);
}

TEST_CASE("Server without HTTP/2 built in reads the HTTP/2 preface as HTTP/1.1", "[server]") {
    // A client with prior knowledge of h2c gets an HTTP/1.1 answer, as from
    // a server that has never heard of HTTP/2: the preface's request line
    // names version 2.0.
    RunningServer server{test_config(IoModel::Events), test_router()};
    Socket client = connect_client(server.port());
    std::string buffer;
    write_string(client, "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n");
    CHECK(read_response(client, buffer).status == 505);
    CHECK(server_closed(client));
}
#endif
