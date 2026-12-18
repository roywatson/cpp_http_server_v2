#include "http/server.hpp"
#include "support/http2.hpp"
#include "support/http_client.hpp"
#include "support/net.hpp"
#include "support/temp_dir.hpp"
#include "support/tls.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using http::IoModel;
using http::Request;
using http::Response;
using http::Router;
using http::ServerConfig;
using http::Socket;
using http::Status;
using http::http2::ErrorCode;
using http::http2::FrameType;
using http::test::connect_client;
using http::test::RunningServer;
using http::test::test_config;
using http::test::TlsClient;
using http::test::write_string;
using http::test::h2::end_headers;
using http::test::h2::end_stream;
using http::test::h2::frame;
using http::test::h2::request_fields;
using http::test::h2::settings;
using http::test::h2::u32;

using namespace std::chrono_literals;

namespace {

Router h2_router() {
    Router router;
    router.get("/hello", [](const Request& request) {
        return Response::text(Status::Ok, std::string{to_string(request.version)} + " hello");
    });
    router.get("/big", [](const Request&) {
        return Response::text(Status::Ok, std::string(std::size_t{1} << 20U, 'b'));
    });
    return router;
}

/// An HTTP/2 client on a plain connection to `port`.
struct PlainH2 {
    Socket socket;
    http::test::h2::Client client;

    explicit PlainH2(std::uint16_t port)
        : socket{connect_client(port)}
        , client{[this](std::span<std::byte> buffer, std::error_code& ec) {
                     return socket.read_some(buffer, ec);
                 },
                 [this](std::string_view bytes) { write_string(socket, bytes); }} {}
};

/// Settings that open the client's windows wide, so responses aren't held
/// up by a client that (being a test) never sends WINDOW_UPDATE.
std::string wide_open() {
    return settings({{0x4, 0x7FFF'FFFF}}) +
           frame(FrameType::WindowUpdate, 0, 0, u32(0x7FFF'FFFF - 65535));
}

struct TlsFiles {
    http::test::TempDir dir;
    http::test::TestCertificate certificate = http::test::make_test_certificate();
    http::TlsOptions files = http::test::write_certificate(dir, certificate);
};

} // namespace

TEST_CASE("Event loops serve HTTP/2 to a client with prior knowledge", "[http2][server]") {
    RunningServer server{test_config(IoModel::Events), h2_router()};
    PlainH2 h2{server.port()};
    h2.client.start(wide_open());
    // Several streams at once on one connection.
    h2.client.send_request(1, request_fields("GET", "/hello"));
    h2.client.send_request(3, request_fields("GET", "/big"));
    h2.client.send_request(5, request_fields("GET", "/hello"));
    CHECK(h2.client.await(1).body == "HTTP/2 hello");
    CHECK(h2.client.await(3).body.size() == std::size_t{1} << 20U);
    CHECK(h2.client.await(5).status() == "200");

    // The same port still serves HTTP/1.1.
    Socket h1 = connect_client(server.port());
    write_string(h1, "GET /hello HTTP/1.1\r\nHost: x\r\n\r\n");
    std::string buffer;
    CHECK(http::test::read_response(h1, buffer).body == "HTTP/1.1 hello");
}

TEST_CASE("Event loops serve HTTP/2 over TLS when ALPN selects it", "[http2][server][tls]") {
    const TlsFiles tls;
    ServerConfig config = test_config(IoModel::Events);
    config.tls = http::make_tls_context(tls.files);
    RunningServer server{std::move(config), h2_router()};

    TlsClient connection{server.port(), tls.certificate, {.alpn = {"h2", "http/1.1"}}};
    CHECK(connection.alpn() == "h2");
    http::test::h2::Client client{[&](std::span<std::byte> buffer, std::error_code& ec) {
                                      return connection.read_some(buffer, ec);
                                  },
                                  [&](std::string_view bytes) { connection.write(bytes); }};
    client.start(wide_open());
    client.send_request(1, request_fields("GET", "/hello"));
    client.send_request(3, request_fields("GET", "/big"));
    CHECK(client.await(1).body == "HTTP/2 hello");
    CHECK(client.await(3).body.size() == std::size_t{1} << 20U);

    // A client that offers only HTTP/1.1 gets it.
    const TlsClient h1{server.port(), tls.certificate, {.alpn = {"http/1.1"}}};
    CHECK(h1.alpn() == "http/1.1");
}

TEST_CASE("HTTP/2 is offered only where it is served", "[http2][server][tls]") {
    const TlsFiles tls;
    SECTION("the thread pool selects http/1.1") {
        ServerConfig config = test_config(IoModel::Threads);
        config.tls = http::make_tls_context(tls.files);
        RunningServer server{std::move(config), h2_router()};
        const TlsClient client{server.port(), tls.certificate, {.alpn = {"h2", "http/1.1"}}};
        CHECK(client.alpn() == "http/1.1");
    }
    SECTION("ServerConfig::http2 turns it off") {
        ServerConfig config = test_config(IoModel::Events);
        config.http2 = false;
        config.tls = http::make_tls_context(tls.files);
        RunningServer server{std::move(config), h2_router()};
        const TlsClient client{server.port(), tls.certificate, {.alpn = {"h2", "http/1.1"}}};
        CHECK(client.alpn() == "http/1.1");
    }
    SECTION("without HTTP/2, the preface is an HTTP/1.1 request it can't serve") {
        ServerConfig config = test_config(IoModel::Events);
        config.http2 = false;
        RunningServer server{std::move(config), h2_router()};
        Socket socket = connect_client(server.port());
        write_string(socket, http::http2::client_preface);
        std::string buffer;
        CHECK(http::test::read_response(socket, buffer).status == 505);
    }
}

TEST_CASE("Stopping the server ends HTTP/2 connections with GOAWAY", "[http2][server]") {
    RunningServer server{test_config(IoModel::Events), h2_router()};
    PlainH2 h2{server.port()};
    h2.client.start(wide_open());
    h2.client.send_request(1, request_fields("GET", "/hello"));
    CHECK(h2.client.await(1).status() == "200");

    server.stop();
    CHECK(h2.client.await_goaway() == ErrorCode::NoError);
    CHECK(h2.client.closed());
}

TEST_CASE("An idle HTTP/2 connection is closed with GOAWAY", "[http2][server][timeouts]") {
    ServerConfig config = test_config(IoModel::Events);
    config.timeouts.idle = 200ms;
    RunningServer server{std::move(config), h2_router()};
    PlainH2 h2{server.port()};
    h2.client.start();
    const auto start = std::chrono::steady_clock::now();
    CHECK(h2.client.await_goaway() == ErrorCode::NoError);
    CHECK(h2.client.closed());
    CHECK(std::chrono::steady_clock::now() - start < 3s);
}

TEST_CASE("PINGs don't keep an HTTP/2 connection open past its timeouts",
          "[http2][server][timeouts]") {
    // The idle and write timeouts run from the connection's last progress:
    // a client sending only PINGs (in 1.6.0) could keep either open forever.
    // Pings go out for 500 ms of a 600 ms timeout; had each reset it, the
    // connection would last until 1100 ms.
    ServerConfig config = test_config(IoModel::Events);
    config.timeouts.idle = 600ms;
    config.timeouts.write = 600ms;
    RunningServer server{std::move(config), h2_router()};
    const auto ping_until_closed = [](PlainH2& h2) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 6; ++i) {
            h2.client.send(frame(FrameType::Ping, 0, 0, "12345678"));
            std::this_thread::sleep_for(100ms);
        }
        CHECK(h2.client.closed());
        return std::chrono::steady_clock::now() - start;
    };

    SECTION("idle") {
        PlainH2 h2{server.port()};
        h2.client.start();
        CHECK(ping_until_closed(h2) < 900ms);
        CHECK(h2.client.tracker().goaway_code() == ErrorCode::NoError);
    }
    SECTION("a response stalled by flow control") {
        PlainH2 h2{server.port()};
        h2.client.start(settings({{0x4, 0}})); // Initial window 0: no DATA.
        h2.client.send(frame(FrameType::Headers, end_headers | end_stream, 1,
                             h2.client.block(request_fields("GET", "/big"))));
        CHECK(ping_until_closed(h2) < 900ms);
    }
}

TEST_CASE("A protocol error ends an HTTP/2 connection", "[http2][server]") {
    RunningServer server{test_config(IoModel::Events), h2_router()};
    PlainH2 h2{server.port()};
    h2.client.start();
    h2.client.send(frame(FrameType::Headers, end_headers, 2,
                         h2.client.block(request_fields("GET", "/hello"))));
    CHECK(h2.client.await_goaway() == ErrorCode::ProtocolError);
    CHECK(h2.client.closed());
}
