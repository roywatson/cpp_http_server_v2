#include "options.hpp"
#include "routes.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>

using Catch::Matchers::ContainsSubstring;
using http::Method;
using http::PathParams;
using http::Request;
using http::Response;
using http::Status;
using http::test::TempDir;

namespace {

struct FileCloser {
    void operator()(std::FILE* file) const noexcept {
        // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): this deleter is where ownership ends
        static_cast<void>(std::fclose(file));
    }
};

/// A logger writing to a temporary file, so the tests' output stays quiet.
struct QuietLogger {
    std::unique_ptr<std::FILE, FileCloser> file{std::tmpfile()};
    http::Logger log{file.get(), {.min_level = http::LogLevel::Warning}};
};

Request request_for(std::string path, Method method = Method::Get) {
    Request request;
    request.method = method;
    request.target = path;
    request.path = std::move(path);
    return request;
}

/// Options with `root` as the document root, otherwise the defaults.
app::Options options_with_root(std::filesystem::path root) {
    app::Options options;
    options.root = std::move(root);
    return options;
}

Response count(std::string text) {
    PathParams params;
    params.add("count", std::move(text));
    return app::count_lines(request_for("/count"), params);
}

/// The whole body of a streamed response.
std::string drain(const Response& response) {
    REQUIRE(response.stream);
    std::string out;
    while (const std::optional<std::string> piece = response.stream()) {
        out += *piece;
    }
    return out;
}

} // namespace

// ---- /echo ------------------------------------------------------------------

TEST_CASE("echo describes the request line", "[app][routes]") {
    const Response response = app::echo(request_for("/echo"));
    CHECK(response.status == Status::Ok);
    CHECK(response.body == "GET /echo HTTP/1.1\n\nheaders:\n");
}

TEST_CASE("echo lists the query, headers, body and trailers", "[app][routes]") {
    Request request = request_for("/echo", Method::Post);
    request.query = "a=1&b=two%20words";
    request.headers.add("Host", "test");
    request.body = "hello";
    request.trailers.add("Checksum", "abc");

    CHECK(app::echo(request).body == "POST /echo HTTP/1.1\n"
                                     "\nquery:\n  a = 1\n  b = two words\n"
                                     "\nheaders:\n  Host: test\n"
                                     "\nbody (5 bytes):\nhello\n"
                                     "\ntrailers:\n  Checksum: abc\n");
}

TEST_CASE("echo leaves out a query it can't parse", "[app][routes]") {
    Request request = request_for("/echo");
    request.query = "a=%zz";
    CHECK_THAT(app::echo(request).body, !ContainsSubstring("query:"));
}

// ---- /count/{count} ---------------------------------------------------------

TEST_CASE("count_lines streams numbered lines", "[app][routes]") {
    const Response response = count("3");
    CHECK(response.status == Status::Ok);
    CHECK(response.headers.get("Content-Type") == "text/plain; charset=utf-8");
    CHECK_FALSE(response.stream_size.has_value()); // Chunked: the length isn't given.
    CHECK(drain(response) == "line 1 of 3\nline 2 of 3\nline 3 of 3\n");
}

TEST_CASE("count_lines accepts zero and the maximum", "[app][routes]") {
    CHECK(drain(count("0")).empty());
    CHECK(count(std::to_string(app::max_count_lines)).status == Status::Ok);
}

TEST_CASE("count_lines answers 404 for anything but a count in range", "[app][routes]") {
    for (const char* text :
         {"", "abc", "3x", "x3", "-1", "+1", " 1", "0x10", "1000001", "99999999999999999999999"}) {
        CAPTURE(text);
        const Response response = count(text);
        CHECK(response.status == Status::NotFound);
        CHECK_FALSE(response.stream);
        CHECK(response.body == "expected a count up to 1000000\n");
    }
}

// ---- make_router ------------------------------------------------------------

TEST_CASE("make_router serves the example routes", "[app][routes]") {
    QuietLogger quiet;
    const TempDir dir;
    const http::Router router =
        app::make_router(options_with_root(dir.path() / "missing"), quiet.log);

    const Response hello = router.handle(request_for("/hello/world"));
    CHECK(hello.body == "Hello, world!\n");
    CHECK(hello.headers.contains("Server-Timing"));

    CHECK(router.handle(request_for("/echo", Method::Post)).body.starts_with("POST /echo"));
    CHECK(router.handle(request_for("/count/2")).stream);
    // Without a document root nothing else is served.
    CHECK(router.handle(request_for("/index.html")).status == Status::NotFound);
}

TEST_CASE("make_router serves static files from the root", "[app][routes]") {
    QuietLogger quiet;
    const TempDir dir;
    dir.write("www/index.html", "<h1>home</h1>");
    dir.make_directory("www/files");
    app::Options options = options_with_root(dir.path() / "www");
    const http::Router router = app::make_router(options, quiet.log);

    CHECK(router.handle(request_for("/")).body == "<h1>home</h1>");
    // The routes above take precedence over the catch-all.
    CHECK(router.handle(request_for("/hello/you")).body == "Hello, you!\n");
    // Directory listings are off unless asked for.
    CHECK(router.handle(request_for("/files/")).status == Status::NotFound);

    options.directory_listing = true;
    const http::Router listing = app::make_router(options, quiet.log);
    CHECK(listing.handle(request_for("/files/")).status == Status::Ok);
}

TEST_CASE("make_router applies the CORS and compression options", "[app][routes]") {
    QuietLogger quiet;
    const TempDir dir;
    Request request = request_for("/count/1000");
    request.headers.add("Origin", "https://example.com");
    request.headers.add("Accept-Encoding", "gzip");

    app::Options options = options_with_root(dir.path() / "missing");
    options.compression = false;
    const http::Router plain = app::make_router(options, quiet.log);
    const Response uncompressed = plain.handle(request);
    CHECK_FALSE(uncompressed.headers.contains("Access-Control-Allow-Origin"));
    CHECK_FALSE(uncompressed.headers.contains("Content-Encoding"));

    options.compression = true;
    options.cors_origins = {"https://example.com"};
    const http::Router configured = app::make_router(options, quiet.log);
    const Response response = configured.handle(request);
    CHECK(response.headers.get("Access-Control-Allow-Origin") == "https://example.com");
    CHECK(response.headers.get("Content-Encoding") == "gzip");
}
