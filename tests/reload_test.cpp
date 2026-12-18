#include "options.hpp"
#include "reload_signal.hpp"
#include "support/http_client.hpp"
#include "support/temp_dir.hpp"
#include "support/tls.hpp"
#include "tls_reload.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using app::ReloadSignal;
using Catch::Matchers::ContainsSubstring;
using http::test::make_test_certificate;
using http::test::RunningServer;
using http::test::TempDir;
using http::test::TestCertificate;
using http::test::TlsClient;
using http::test::write_certificate;

using namespace std::chrono_literals;

// The ReloadSignal tests raise real SIGHUPs in the test process. While a
// ReloadSignal exists they are caught; ReloadSignal puts back the previous
// handler when it goes.

namespace {

/// The handler currently installed for SIGHUP.
void (*current_hup_handler())(int) {
    struct sigaction action{};
    REQUIRE(::sigaction(SIGHUP, nullptr, &action) == 0);
    return action.sa_handler;
}

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): this deleter is where ownership ends
        static_cast<void>(std::fclose(file));
    }
};

/// A logger writing to a temporary file that a test can read back.
class CapturedLog {
public:
    [[nodiscard]] http::Logger& log() noexcept { return log_; }

    [[nodiscard]] std::string contents() {
        log_.flush();
        REQUIRE(std::fseek(file_.get(), 0, SEEK_SET) == 0);
        std::string out;
        std::vector<char> chunk(4096);
        while (const std::size_t n = std::fread(chunk.data(), 1, chunk.size(), file_.get())) {
            out.append(chunk.data(), n);
        }
        return out;
    }

private:
    std::unique_ptr<std::FILE, FileCloser> file_{std::tmpfile()};
    http::Logger log_{file_.get(), {.min_level = http::LogLevel::Info, .timestamps = false}};
};

/// A request over TLS, trusting only `trusted`. Throws if the handshake fails.
std::string get_hello(std::uint16_t port, const TestCertificate& trusted) {
    TlsClient client{port, trusted};
    client.write("GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    return client.read_response().body;
}

http::Router hello_router() {
    http::Router router;
    router.get("/hello", [](const http::Request&) {
        return http::Response::text(http::Status::Ok, "hello");
    });
    return router;
}

/// An HTTPS server whose certificate files are where `options` says.
struct HttpsApp {
    TempDir dir;
    TestCertificate first = make_test_certificate();
    app::Options options = make_options();
    RunningServer server{config(), hello_router()};

    [[nodiscard]] app::Options make_options() const {
        const http::TlsOptions files = write_certificate(dir, first);
        app::Options result;
        result.tls_certificate = files.certificate_chain;
        result.tls_key = files.private_key;
        return result;
    }

    [[nodiscard]] http::ServerConfig config() const {
        http::ServerConfig result = http::test::test_config();
        result.tls = http::make_tls_context(
            {.certificate_chain = options.tls_certificate, .private_key = options.tls_key});
        return result;
    }
};

} // namespace

// ---- ReloadSignal -----------------------------------------------------------

TEST_CASE("ReloadSignal calls back on SIGHUP", "[app][signals][reload]") {
    std::binary_semaphore called{0};
    const ReloadSignal reload{[&] { called.release(); }};

    REQUIRE(std::raise(SIGHUP) == 0);
    CHECK(called.try_acquire_for(5s));

    // And again: it keeps handling signals.
    REQUIRE(std::raise(SIGHUP) == 0);
    CHECK(called.try_acquire_for(5s));
}

TEST_CASE("ReloadSignal combines signals that arrive during a reload", "[app][signals][reload]") {
    std::binary_semaphore started{0};
    std::binary_semaphore finish{0};
    std::atomic<int> calls{0};
    {
        const ReloadSignal reload{[&] {
            if (calls.fetch_add(1) == 0) {
                started.release();
                // No Catch2 assertion here: this is the reload thread.
                static_cast<void>(finish.try_acquire_for(5s));
            }
        }};
        REQUIRE(std::raise(SIGHUP) == 0);
        REQUIRE(started.try_acquire_for(5s));
        // Three more while the first reload is still running.
        for (int i = 0; i < 3; ++i) {
            REQUIRE(std::raise(SIGHUP) == 0);
        }
        finish.release();
        // Give the thread time to read the three bytes before stopping it.
        for (int i = 0; i < 500 && calls.load() < 2; ++i) {
            std::this_thread::sleep_for(1ms);
        }
    }
    // The bytes may be read in one go or not; either way no more than one
    // call each, and at least one for the three.
    CHECK(calls.load() >= 2);
    CHECK(calls.load() <= 4);
}

TEST_CASE("ReloadSignal survives a callback that throws", "[app][signals][reload]") {
    std::binary_semaphore called{0};
    const ReloadSignal reload{[&] {
        called.release();
        throw std::runtime_error("reload failed");
    }};
    REQUIRE(std::raise(SIGHUP) == 0);
    CHECK(called.try_acquire_for(5s));
    REQUIRE(std::raise(SIGHUP) == 0);
    CHECK(called.try_acquire_for(5s));
}

TEST_CASE("Only one ReloadSignal may exist at a time", "[app][signals][reload]") {
    {
        const ReloadSignal first{[] {}};
        CHECK_THROWS_AS(ReloadSignal{[] {}}, std::logic_error);
    }
    CHECK_NOTHROW(ReloadSignal{[] {}});
}

TEST_CASE("ReloadSignal restores the previous SIGHUP handler", "[app][signals][reload]") {
    const auto previous = current_hup_handler();
    {
        const ReloadSignal reload{[] {}};
        CHECK(current_hup_handler() != previous);
    }
    CHECK(current_hup_handler() == previous);
}

// ---- reload_tls -------------------------------------------------------------

TEST_CASE("reload_tls serves a renewed certificate to new connections", "[app][tls][reload]") {
    HttpsApp https;
    CapturedLog captured;
    CHECK(get_hello(https.server.port(), https.first) == "hello");

    // Renew: new files in the same place, as a certificate tool would.
    const TestCertificate renewed = make_test_certificate();
    static_cast<void>(write_certificate(https.dir, renewed));
    app::reload_tls(https.server.server(), https.options, captured.log());

    CHECK(get_hello(https.server.port(), renewed) == "hello");
    CHECK_THROWS(get_hello(https.server.port(), https.first));
    CHECK_THAT(captured.contents(),
               ContainsSubstring("reloaded the TLS certificate: serving HTTPS as CN=localhost"));
}

TEST_CASE("reload_tls keeps the old certificate if the new one won't load", "[app][tls][reload]") {
    HttpsApp https;
    CapturedLog captured;
    const auto before = https.server.server().tls();

    SECTION("a certificate file half written") {
        https.dir.write("cert.pem", "-----BEGIN CERTIFICATE-----\nMIIB");
    }
    SECTION("a key that doesn't match the certificate") {
        https.dir.write("key.pem", make_test_certificate().private_key_pem);
    }
    SECTION("a key-exchange group OpenSSL doesn't know") {
        https.options.tls_groups = "no-such-group";
    }
    app::reload_tls(https.server.server(), https.options, captured.log());

    CHECK(https.server.server().tls() == before);
    CHECK(get_hello(https.server.port(), https.first) == "hello");
    CHECK_THAT(captured.contents(),
               ContainsSubstring("ERROR reloading the TLS certificate failed, so the old one "
                                 "stays"));
}

TEST_CASE("reload_tls applies the TLS groups", "[app][tls][reload]") {
    HttpsApp https;
    CapturedLog captured;
    https.options.tls_groups = "P-256";
    app::reload_tls(https.server.server(), https.options, captured.log());

    CHECK(TlsClient{https.server.port(), https.first, {.groups = "X25519:P-256"}}.group() ==
          "secp256r1");
    CHECK_THROWS(TlsClient{https.server.port(), https.first, {.groups = "X25519"}});
}

TEST_CASE("reload_tls does nothing for a plain HTTP server", "[app][tls][reload]") {
    RunningServer plain{http::test::test_config(), hello_router()};
    CapturedLog captured;
    app::reload_tls(plain.server(), app::Options{}, captured.log());
    CHECK(plain.server().tls() == nullptr);
    CHECK_THAT(captured.contents(), ContainsSubstring("no certificate to reload"));
}
