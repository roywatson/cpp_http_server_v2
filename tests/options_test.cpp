#include "options.hpp"
#include "support/catch_strings.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <initializer_list>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

using app::Exit;
using app::Options;
using app::ParseResult;

namespace {

ParseResult parse(std::initializer_list<std::string_view> args) {
    const std::vector<std::string_view> list{args};
    return app::parse_options(list);
}

Options options_from(std::initializer_list<std::string_view> args) {
    ParseResult result = parse(args);
    REQUIRE(std::holds_alternative<Options>(result));
    return std::get<Options>(std::move(result));
}

Exit exit_from(std::initializer_list<std::string_view> args) {
    ParseResult result = parse(args);
    REQUIRE(std::holds_alternative<Exit>(result));
    return std::get<Exit>(std::move(result));
}

} // namespace

TEST_CASE("parse_options gives the defaults for no arguments", "[options]") {
    const Options options = options_from({});
    CHECK(options.host == "127.0.0.1");
    CHECK(options.port == 8080);
    CHECK(options.root == "www");
    CHECK(options.threads == http::default_thread_count());
    CHECK(options.loops == http::default_loop_count());
    CHECK(options.access_log);
}

TEST_CASE("parse_options reads every option", "[options]") {
    const Options options =
        options_from({"--host", "0.0.0.0", "-p", "9000", "--root", "/srv/www", "-t", "8", "--queue",
                      "32", "--io", "events", "--loops", "3", "--max-connections", "500",
                      "--log-level", "warn", "--no-access-log"});
    CHECK(options.host == "0.0.0.0");
    CHECK(options.port == 9000);
    CHECK(options.root == "/srv/www");
    CHECK(options.threads == 8);
    CHECK(options.queue == 32);
    CHECK(options.io == http::IoModel::Events);
    CHECK(options.loops == 3);
    CHECK(options.max_connections == 500);
    CHECK(options.log_level == http::LogLevel::Warning);
    CHECK_FALSE(options.access_log);
}

TEST_CASE("parse_options reads --tls-cert and --tls-key together", "[options]") {
    const auto options = options_from({"--tls-cert", "cert.pem", "--tls-key=key.pem"});
    CHECK(options.tls_certificate == "cert.pem");
    CHECK(options.tls_key == "key.pem");
    CHECK(options_from({}).tls_certificate.empty());
    const Exit cert_only = exit_from({"--tls-cert", "cert.pem"});
    CHECK(cert_only.status == 2);
    CHECK_THAT(cert_only.message, Catch::Matchers::ContainsSubstring("go together"));
    const Exit key_only = exit_from({"--tls-key", "key.pem"});
    CHECK(key_only.status == 2);
    CHECK_THAT(key_only.message, Catch::Matchers::ContainsSubstring("go together"));
}

TEST_CASE("parse_options reads --tls-groups, only with a certificate", "[options]") {
    const auto options = options_from(
        {"--tls-cert", "cert.pem", "--tls-key", "key.pem", "--tls-groups", "X25519:P-256"});
    CHECK(options.tls_groups == "X25519:P-256");
    const http::TlsOptions tls = app::tls_options(options);
    CHECK(tls.certificate_chain == "cert.pem");
    CHECK(tls.private_key == "key.pem");
    CHECK(tls.groups == "X25519:P-256");
    CHECK(options_from({}).tls_groups.empty());

    const Exit alone = exit_from({"--tls-groups", "X25519"});
    CHECK(alone.status == 2);
    CHECK_THAT(alone.message, Catch::Matchers::ContainsSubstring("needs --tls-cert"));
    const Exit empty = exit_from({"--tls-cert", "c.pem", "--tls-key", "k.pem", "--tls-groups="});
    CHECK(empty.status == 2);
    CHECK_THAT(empty.message, Catch::Matchers::ContainsSubstring("invalid TLS groups"));
}

TEST_CASE("parse_options reads --no-http2", "[options]") {
    CHECK(options_from({}).http2 == http::http2_available);
    CHECK_FALSE(options_from({"--no-http2"}).http2);
    CHECK(exit_from({"--no-http2=1"}).status == 2);
}

TEST_CASE("parse_options reads --no-gzip", "[options]") {
    CHECK(options_from({}).compression);
    CHECK_FALSE(options_from({"--no-gzip"}).compression);
    CHECK(exit_from({"--no-gzip=1"}).status == 2);
}

TEST_CASE("parse_options reads --list-dirs", "[options]") {
    CHECK_FALSE(options_from({}).directory_listing);
    CHECK(options_from({"--list-dirs"}).directory_listing);
    CHECK(exit_from({"--list-dirs=yes"}).status == 2);
}

TEST_CASE("parse_options collects repeated --cors origins", "[options]") {
    CHECK(options_from({}).cors_origins.empty());
    const Options options =
        options_from({"--cors", "https://a.example", "--cors=https://b.example"});
    CHECK(options.cors_origins ==
          std::vector<std::string>{"https://a.example", "https://b.example"});
}

TEST_CASE("parse_options accepts --name=value", "[options]") {
    const Options options = options_from({"--port=0", "--threads=2", "--log-level=debug"});
    CHECK(options.port == 0);
    CHECK(options.threads == 2);
    CHECK(options.log_level == http::LogLevel::Debug);
}

TEST_CASE("parse_options handles --help and --version", "[options]") {
    const Exit help = exit_from({"--port", "1", "-h"});
    CHECK(help.status == 0);
    CHECK_THAT(help.message, Catch::Matchers::StartsWith("Usage: cpp_http_server"));

    const Exit version = exit_from({"--version"});
    CHECK(version.status == 0);
    CHECK_THAT(version.message, Catch::Matchers::StartsWith("cpp_http_server "));
}

TEST_CASE("parse_options rejects bad arguments with status 2", "[options]") {
    const auto rejects = [](std::initializer_list<std::string_view> args, std::string_view why) {
        const Exit exit = exit_from(args);
        CHECK(exit.status == 2);
        CHECK_THAT(exit.message, Catch::Matchers::ContainsSubstring(std::string{why}));
    };
    rejects({"--bogus"}, "unknown option '--bogus'");
    rejects({"serve"}, "unknown option 'serve'");
    rejects({"--port"}, "needs a value");
    rejects({"--port", "65536"}, "invalid port");
    rejects({"--port", "-1"}, "invalid port");
    rejects({"--port", "80x"}, "invalid port");
    rejects({"--port="}, "invalid port");
    rejects({"--cors="}, "invalid CORS origin");
    rejects({"--threads", "0"}, "invalid thread count");
    rejects({"--threads", "100000"}, "invalid thread count");
    rejects({"--queue", "0"}, "invalid queue size");
    rejects({"--io", "fibers"}, "invalid I/O model");
    rejects({"--loops", "0"}, "invalid loop count");
    rejects({"--loops", "5000"}, "invalid loop count");
    rejects({"--max-connections", "0"}, "invalid connection limit");
    rejects({"--log-level", "loud"}, "invalid log level");
    rejects({"--no-access-log=yes"}, "doesn't take a value");
}
