#include "http/server.hpp"
#include "http/tls.hpp"
#include "support/http_client.hpp"
#include "support/net.hpp"
#include "support/temp_dir.hpp"
#include "support/tls.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <openssl/ssl.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

using http::IoModel;
using http::Request;
using http::Response;
using http::Router;
using http::ServerConfig;
using http::Socket;
using http::Status;
using http::TlsContext;
using http::TlsError;
using http::TlsOptions;
using http::test::connect_client;
using http::test::make_test_certificate;
using http::test::RunningServer;
using http::test::server_closed;
using http::test::TempDir;
using http::test::TestCertificate;
using http::test::TlsClient;
using http::test::write_certificate;
using http::test::write_string;

using namespace std::chrono_literals;

namespace {

/// One certificate for the whole test run: making a key takes a moment.
const TestCertificate& certificate() {
    static const TestCertificate shared = make_test_certificate();
    return shared;
}

constexpr std::size_t big_size = std::size_t{4} * 1024 * 1024;

/// The byte at `i` of the large test bodies: varied, so a misplaced or
/// repeated block would be caught.
char big_byte(std::size_t i) {
    return static_cast<char>('a' + (((i / 7) + (i % 13)) % 26));
}

std::string big_body() {
    std::string body(big_size, '\0');
    for (std::size_t i = 0; i < body.size(); ++i) {
        body[i] = big_byte(i);
    }
    return body;
}

Router tls_router() {
    Router router;
    router.get("/hello", [](const Request&) { return Response::text(Status::Ok, "hello"); });
    router.post("/echo",
                [](const Request& request) { return Response::text(Status::Ok, request.body); });
    router.get("/whole", [](const Request&) { return Response::text(Status::Ok, big_body()); });
    router.get("/streamed", [](const Request&) {
        return Response::streaming(Status::Ok, "text/plain",
                                   [sent = std::size_t{0}]() mutable -> std::optional<std::string> {
                                       constexpr std::size_t piece = std::size_t{64} * 1024;
                                       if (sent == big_size) {
                                           return std::nullopt;
                                       }
                                       std::string out(piece, '\0');
                                       for (char& c : out) {
                                           c = big_byte(sent++);
                                       }
                                       return out;
                                   });
    });
    return router;
}

/// A TLS server for a test, with its certificate files and a record of
/// any errors it reports (which should be none).
class TlsServer {
public:
    explicit TlsServer(IoModel io, std::chrono::milliseconds idle = 2s)
        : server_{config(io, idle), tls_router()} {}

    ~TlsServer() { server_.stop(); }

    TlsServer(const TlsServer&) = delete;
    TlsServer& operator=(const TlsServer&) = delete;
    TlsServer(TlsServer&&) = delete;
    TlsServer& operator=(TlsServer&&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return server_.port(); }

    void stop() { server_.stop(); }

    void set_tls(std::shared_ptr<const TlsContext> tls) {
        server_.server().set_tls(std::move(tls));
    }

    [[nodiscard]] std::shared_ptr<const TlsContext> tls() { return server_.server().tls(); }

    /// Where the server's certificate files are.
    [[nodiscard]] TlsOptions files() const {
        return {.certificate_chain = dir_.path() / "cert.pem",
                .private_key = dir_.path() / "key.pem"};
    }

    [[nodiscard]] std::vector<std::string> errors() const {
        const std::scoped_lock lock{errors_->mutex};
        return errors_->messages;
    }

private:
    struct Errors {
        std::mutex mutex;
        std::vector<std::string> messages;
    };

    ServerConfig config(IoModel io, std::chrono::milliseconds idle) {
        ServerConfig config = http::test::test_config(io);
        config.timeouts.idle = idle;
        config.parser_limits.max_body_bytes = std::size_t{1024} * 1024;
        config.tls = http::make_tls_context(write_certificate(dir_, certificate()));
        config.on_error = [errors = errors_](std::string_view message) {
            const std::scoped_lock lock{errors->mutex};
            errors->messages.emplace_back(message);
        };
        return config;
    }

    TempDir dir_;
    std::shared_ptr<Errors> errors_ = std::make_shared<Errors>();
    RunningServer server_;
};

/// Everything until the connection ends, through TLS.
std::string read_all(TlsClient& client) {
    std::string out;
    std::array<std::byte, 16384> chunk{};
    for (;;) {
        std::error_code ec;
        const std::size_t n = client.read_some(chunk, ec);
        if (ec || n == 0) {
            return out;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        out.append(reinterpret_cast<const char*>(chunk.data()), n);
    }
}

} // namespace

// ---- TlsContext -------------------------------------------------------------------

TEST_CASE("TlsContext loads a certificate and key", "[tls]") {
    const TempDir dir;
    const TlsContext context{write_certificate(dir, certificate())};
    CHECK(context.native_handle() != nullptr);
    CHECK(context.subject() == "CN=localhost");
}

TEST_CASE("TlsContext reports what failed to load", "[tls]") {
    const TempDir dir;
    const TlsOptions good = write_certificate(dir, certificate());

    SECTION("a missing certificate file") {
        CHECK_THROWS_MATCHES(TlsContext({.certificate_chain = dir.path() / "missing.pem",
                                         .private_key = good.private_key}),
                             TlsError,
                             Catch::Matchers::MessageMatches(
                                 Catch::Matchers::ContainsSubstring("certificate chain") &&
                                 Catch::Matchers::ContainsSubstring("missing.pem")));
    }
    SECTION("a missing key file") {
        CHECK_THROWS_MATCHES(
            TlsContext({.certificate_chain = good.certificate_chain,
                        .private_key = dir.path() / "nokey.pem"}),
            TlsError,
            Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("private key") &&
                                            Catch::Matchers::ContainsSubstring("nokey.pem")));
    }
    SECTION("a file that isn't PEM") {
        dir.write("junk.pem", "not a certificate");
        CHECK_THROWS_AS(TlsContext({.certificate_chain = dir.path() / "junk.pem",
                                    .private_key = good.private_key}),
                        TlsError);
    }
    SECTION("a key-exchange group OpenSSL doesn't know") {
        TlsOptions options = good;
        options.groups = "X25519:no-such-group";
        CHECK_THROWS_MATCHES(
            TlsContext(options), TlsError,
            Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("TLS groups") &&
                                            Catch::Matchers::ContainsSubstring("no-such-group")));
    }
    SECTION("a key that belongs to another certificate") {
        const TempDir other;
        const TlsOptions mismatched = write_certificate(other, make_test_certificate());
        CHECK_THROWS_MATCHES(
            TlsContext({.certificate_chain = good.certificate_chain,
                        .private_key = mismatched.private_key}),
            TlsError,
            Catch::Matchers::MessageMatches(Catch::Matchers::ContainsSubstring("doesn't match")));
    }
}

// ---- Serving over TLS ---------------------------------------------------------------

TEST_CASE("TLS server answers requests on a keep-alive connection", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{server.port(), certificate()};
    CHECK(client.version() == "TLSv1.3");
    CHECK(client.alpn() == "http/1.1");

    for (int i = 0; i < 3; ++i) {
        client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
        const auto response = client.read_response();
        CHECK(response.status == 200);
        CHECK(response.body == "hello");
    }
    CHECK(server.errors().empty());
}

TEST_CASE("TLS server accepts TLS 1.2", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{
        server.port(), certificate(), {.alpn = {"http/1.1"}, .max_version = TLS1_2_VERSION}};
    CHECK(client.version() == "TLSv1.2");
    client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(client.read_response().body == "hello");
}

TEST_CASE("TLS server agrees keys only in the groups it is given", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};
    TlsOptions options = server.files();
    options.groups = "X25519:P-256";
    server.set_tls(make_tls_context(options));

    // The client's defaults include X25519, which it sends a key share for.
    CHECK(TlsClient{server.port(), certificate()}.group() == "x25519");
    // The server's order doesn't override the client's key share.
    CHECK(TlsClient{server.port(), certificate(), {.groups = "P-256:X25519"}}.group() ==
          "secp256r1");
    // A client offering only one of the groups gets it.
    CHECK(TlsClient{server.port(), certificate(), {.groups = "P-384:P-256"}}.group() ==
          "secp256r1");
    // One offering neither can't connect.
    CHECK_THROWS(TlsClient{server.port(), certificate(), {.groups = "P-384"}});
}

TEST_CASE("TLS server negotiates no ALPN protocol it doesn't speak", "[tls][server]") {
    // The thread pool speaks HTTP/1.1 only, and so do the event loops in a
    // build without HTTP/2. (The event loops' h2 is in http2_server_test.)
#if HTTP_ENABLE_HTTP2
    const IoModel io = IoModel::Threads;
#else
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
#endif
    CAPTURE(io);
    const TlsServer server{io};
    SECTION("a client offering only h2 gets no ALPN answer, and can still use HTTP/1.1") {
        TlsClient client{server.port(), certificate(), {.alpn = {"h2"}, .max_version = 0}};
        CHECK(client.alpn().empty());
        client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(client.read_response().body == "hello");
    }
    SECTION("a client offering h2 and http/1.1 gets http/1.1") {
        TlsClient client{
            server.port(), certificate(), {.alpn = {"h2", "http/1.1"}, .max_version = 0}};
        CHECK(client.alpn() == "http/1.1");
    }
    SECTION("a client without ALPN") {
        TlsClient client{server.port(), certificate(), {.alpn = {}, .max_version = 0}};
        CHECK(client.alpn().empty());
        client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
        CHECK(client.read_response().body == "hello");
    }
}

TEST_CASE("TLS server answers pipelined requests in order", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{server.port(), certificate()};
    client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n"
                 "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\nabc"
                 "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(client.read_response().body == "hello");
    CHECK(client.read_response().body == "abc");
    CHECK(client.read_response().body == "hello");
}

TEST_CASE("TLS server sends large bodies, whole and streamed", "[tls][server]") {
    // Larger than the socket buffers, so writes would block and are
    // resumed: in the event loop, after OpenSSL asked to wait.
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{server.port(), certificate()};
    const std::string expected = big_body();

    client.write("GET /whole HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const auto whole = client.read_response();
    CHECK(whole.status == 200);
    CHECK(whole.body.size() == expected.size());
    CHECK(whole.body == expected);

    client.write("GET /streamed HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const auto streamed = client.read_response();
    CHECK(streamed.headers.get("Transfer-Encoding") == "chunked");
    CHECK(streamed.body == expected);
    CHECK(server.errors().empty());
}

TEST_CASE("TLS server reads a large request body", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{server.port(), certificate()};
    const std::string body = big_body().substr(0, std::size_t{512} * 1024);
    client.write(std::format("POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: {}\r\n\r\n",
                             body.size()) +
                 body);
    CHECK(client.read_response().body == body);
}

TEST_CASE("TLS server ends a connection with close_notify", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    TlsClient client{server.port(), certificate()};

    SECTION("when the client asks to close") {
        client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
        CHECK(client.read_response().body == "hello");
    }
    SECTION("after a close-delimited body, so the client can tell it is complete") {
        client.write("GET /streamed HTTP/1.0\r\n\r\n");
        const std::string all = read_all(client);
        CHECK(all.ends_with(big_body().substr(big_size - 100)));
    }
    std::array<std::byte, 64> rest{};
    std::error_code ec;
    CHECK(client.read_some(rest, ec) == 0);
    CHECK_FALSE(ec);
    CHECK(client.received_close_notify());
}

TEST_CASE("TLS server closes a connection that sends plain HTTP", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io};
    Socket plain = connect_client(server.port());
    write_string(plain, "GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");

    // At most a TLS alert comes back, never an HTTP response.
    std::string received;
    std::array<std::byte, 1024> chunk{};
    for (;;) {
        std::error_code ec;
        const std::size_t n = plain.read_some(chunk, ec);
        if (ec || n == 0) {
            CHECK((!ec || ec == std::errc::connection_reset));
            break;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        received.append(reinterpret_cast<const char*>(chunk.data()), n);
    }
    CHECK_FALSE(received.starts_with("HTTP/"));

    // A failed handshake is the client's problem, not an error to report.
    CHECK(server.errors().empty());
    TlsClient client{server.port(), certificate()};
    client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(client.read_response().body == "hello");
}

TEST_CASE("TLS server times out a handshake that never finishes", "[tls][server][timeouts]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    const TlsServer server{io, 300ms};
    Socket silent = connect_client(server.port());
    Socket stalled = connect_client(server.port());
    // The first bytes of a ClientHello: a handshake record header, then
    // nothing more.
    write_string(stalled, std::string_view{"\x16\x03\x01\x02\x00\x01", 6});

    const auto start = std::chrono::steady_clock::now();
    CHECK(server_closed(silent));
    CHECK(server_closed(stalled));
    CHECK(std::chrono::steady_clock::now() - start < 3s);
    CHECK(server.errors().empty());
}

TEST_CASE("A busy thread pool doesn't shed a connection mid-handshake", "[tls][server]") {
    // The pool closes idle connections while others wait for a worker. A
    // TLS connection whose handshake has begun isn't idle: closing it
    // would waste the handshake, and under load made clients fail.
    ServerConfig config = http::test::test_config(IoModel::Threads);
    config.threads = 1;
    config.timeouts.idle = 2s;
    const TempDir dir;
    config.tls = http::make_tls_context(write_certificate(dir, certificate()));
    RunningServer server{std::move(config), tls_router()};

    // The start of a ClientHello, then nothing: the one worker waits for more.
    Socket handshaking = connect_client(server.port());
    write_string(handshaking, std::string_view{"\x16\x03\x01\x02\x00\x01", 6});
    std::this_thread::sleep_for(100ms);
    // Another connection, queued for the busy worker: the pool is saturated.
    const Socket waiting = connect_client(server.port());

    handshaking.set_receive_timeout(500ms);
    CHECK_FALSE(server_closed(handshaking));
}

TEST_CASE("A request whose first TLS record is still arriving isn't idle", "[tls][server]") {
    // Request bytes can't be decrypted until their whole record has
    // arrived. Before then the connection looked idle, so a stop (or, in
    // the thread pool, load) closed it on a request already being sent.
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};
    TlsClient client{server.port(), certificate()};
    const std::string records = client.seal("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    const std::size_t half = records.size() / 2;
    client.write_raw(std::string_view{records}.substr(0, half));
    std::this_thread::sleep_for(100ms); // The server has read the first half.

    // A graceful stop closes idle connections, but finishes requests.
    const std::jthread stopper{[&] { server.stop(); }};
    std::this_thread::sleep_for(200ms); // Longer than the idle grace on stop.
    client.write_raw(std::string_view{records}.substr(half));
    CHECK(client.read_response().body == "hello");
}

TEST_CASE("TLS server stops with idle TLS connections open", "[tls][server]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};
    TlsClient idle{server.port(), certificate()};
    idle.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(idle.read_response().body == "hello");

    const auto start = std::chrono::steady_clock::now();
    server.stop();
    CHECK(std::chrono::steady_clock::now() - start < 1s);
}

// ---- Replacing the certificate ------------------------------------------------------

TEST_CASE("TLS server uses a new certificate for new connections", "[tls][server][reload]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};

    // A connection made with the first certificate, kept open throughout.
    TlsClient before{server.port(), certificate()};
    before.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(before.read_response().body == "hello");

    const TestCertificate renewed = make_test_certificate();
    const TempDir dir;
    const std::shared_ptr<const TlsContext> context =
        http::make_tls_context(write_certificate(dir, renewed));
    server.set_tls(context);
    CHECK(server.tls() == context);

    // New connections get the new certificate: a client trusting only the
    // old one rejects it, and one trusting the new one is served.
    CHECK_THROWS_WITH(TlsClient(server.port(), certificate()),
                      Catch::Matchers::ContainsSubstring("TLS handshake failed"));
    TlsClient after{server.port(), renewed};
    after.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(after.read_response().body == "hello");

    // The connection made before keeps its session.
    before.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
    CHECK(before.read_response().body == "hello");
}

TEST_CASE("Server::set_tls refuses what it can't do", "[tls][server][reload]") {
    const TempDir dir;
    const auto context = http::make_tls_context(write_certificate(dir, certificate()));

    SECTION("a plain HTTP server can't start serving TLS") {
        RunningServer plain{http::test::test_config(), Router{}};
        CHECK(plain.server().tls() == nullptr);
        CHECK_THROWS_AS(plain.server().set_tls(context), std::logic_error);
    }
    SECTION("a TLS server can't drop TLS") {
        TlsServer server{IoModel::Threads};
        CHECK_THROWS_AS(server.set_tls(nullptr), std::invalid_argument);
        CHECK(server.tls() != nullptr);
    }
}

TEST_CASE("TLS server replaces its certificate while clients connect",
          "[tls][server][reload][concurrency]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};
    // The same certificate, reloaded into a new context again and again: the
    // clients keep trusting it, and every replacement races with handshakes.
    const TlsOptions files = server.files();
    std::atomic<bool> done{false};
    std::jthread reloader{[&] {
        while (!done.load()) {
            server.set_tls(http::make_tls_context(files));
            std::this_thread::sleep_for(1ms);
        }
    }};

    constexpr int clients = 4;
    constexpr int connections = 10;
    std::mutex mutex;
    std::vector<std::string> failures;
    {
        std::vector<std::jthread> threads;
        threads.reserve(clients);
        for (int c = 0; c < clients; ++c) {
            threads.emplace_back([&] {
                for (int i = 0; i < connections; ++i) {
                    try {
                        TlsClient client{server.port(), certificate()};
                        client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\n"
                                     "Connection: close\r\n\r\n");
                        if (client.read_response().body != "hello") {
                            const std::scoped_lock lock{mutex};
                            failures.emplace_back("wrong answer");
                        }
                    } catch (const std::exception& e) {
                        const std::scoped_lock lock{mutex};
                        failures.emplace_back(e.what());
                    }
                }
            });
        }
    }
    done.store(true);
    reloader.join();
    for (const std::string& failure : failures) {
        UNSCOPED_INFO(failure);
    }
    CHECK(failures.empty());
    CHECK(server.errors().empty());
}

TEST_CASE("TLS server serves many clients at once", "[tls][server][concurrency]") {
    const IoModel io = GENERATE(IoModel::Threads, IoModel::Events);
    CAPTURE(io);
    TlsServer server{io};
    constexpr int clients = 8;
    constexpr int connections = 5;
    constexpr int requests = 3;
    std::mutex mutex;
    std::vector<std::string> failures;
    {
        std::vector<std::jthread> threads;
        threads.reserve(clients);
        for (int c = 0; c < clients; ++c) {
            threads.emplace_back([&, c] {
                // As a real client would: reconnect when the server says
                // "Connection: close", and retry a request whose connection
                // closed before it was answered, which the thread pool does
                // to idle connections when every worker is busy.
                try {
                    for (int i = 0; i < connections; ++i) {
                        auto client = std::make_unique<TlsClient>(server.port(), certificate());
                        for (int r = 0; r < requests; ++r) {
                            const std::string body = std::format("{}-{}-{}", c, i, r);
                            const std::string request =
                                std::format("POST /echo HTTP/1.1\r\nHost: localhost\r\n"
                                            "Content-Length: {}\r\n\r\n{}",
                                            body.size(), body);
                            std::optional<http::test::ClientResponse> response;
                            for (int attempt = 0; !response && attempt < 4; ++attempt) {
                                try {
                                    client->write(request);
                                    response = client->read_response();
                                } catch (const std::exception&) {
                                    client =
                                        std::make_unique<TlsClient>(server.port(), certificate());
                                }
                            }
                            if (!response || response->body != body) {
                                const std::scoped_lock lock{mutex};
                                failures.push_back("no or wrong answer for " + body);
                            } else if (response->headers.get("Connection") == "close") {
                                client = std::make_unique<TlsClient>(server.port(), certificate());
                            }
                        }
                    }
                } catch (const std::exception& e) {
                    const std::scoped_lock lock{mutex};
                    failures.emplace_back(e.what());
                }
            });
        }
    }
    for (const std::string& failure : failures) {
        UNSCOPED_INFO(failure);
    }
    CHECK(failures.empty());
    CHECK(server.errors().empty());
}
