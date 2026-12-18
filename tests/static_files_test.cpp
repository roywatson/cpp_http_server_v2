#include "http/http_date.hpp"
#include "http/mime.hpp"
#include "http/static_files.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <stdexcept>
#include <string>

using http::Method;
using http::Request;
using http::Response;
using http::Router;
using http::StaticFiles;
using http::StaticFilesOptions;
using http::Status;
using http::test::TempDir;

namespace {

/// A site with a nested directory, a file outside the root, and a hidden file
/// and directory.
///
///     <tmp>/secret.txt          outside the root
///     <tmp>/www/index.html
///     <tmp>/www/css/site.css
///     <tmp>/www/docs/index.html
///     <tmp>/www/empty/          no index file
///     <tmp>/www/.env
///     <tmp>/www/css/.hidden/x
struct Site {
    TempDir dir;
    std::filesystem::path root = dir.path() / "www";

    Site() {
        dir.write("secret.txt", "top secret");
        dir.write("www/index.html", "<h1>home</h1>");
        dir.write("www/css/site.css", "body {}");
        dir.write("www/docs/index.html", "<h1>docs</h1>");
        dir.make_directory("www/empty");
        dir.write("www/.env", "PASSWORD=hunter2");
        dir.write("www/css/.hidden/x", "hidden");
    }

    [[nodiscard]] Router router(StaticFilesOptions options = {}) const {
        Router r;
        r.get("/{path...}", StaticFiles{root, std::move(options)});
        return r;
    }
};

Response get(const Router& router, std::string path, Method method = Method::Get) {
    Request request;
    request.method = method;
    request.target = path;
    request.path = std::move(path);
    return router.handle(request);
}

} // namespace

// ---- MIME types -------------------------------------------------------------

TEST_CASE("mime_type is chosen by extension", "[static][mime]") {
    CHECK(http::mime_type("index.html") == "text/html; charset=utf-8");
    CHECK(http::mime_type("css/site.css") == "text/css; charset=utf-8");
    CHECK(http::mime_type("app.js") == "text/javascript; charset=utf-8");
    CHECK(http::mime_type("logo.PNG") == "image/png");
    CHECK(http::mime_type("archive.tar.gz") == "application/gzip");
}

TEST_CASE("mime_type falls back to application/octet-stream", "[static][mime]") {
    CHECK(http::mime_type("README") == "application/octet-stream");
    CHECK(http::mime_type("file.unknown") == "application/octet-stream");
    CHECK(http::mime_type(".profile") == "application/octet-stream");
    CHECK(http::mime_type("dir.v2/file") == "application/octet-stream");
    CHECK(http::mime_type("") == "application/octet-stream");
}

// ---- Serving files ----------------------------------------------------------

TEST_CASE("StaticFiles serves a file with its metadata", "[static]") {
    const Site site;
    const Response response = get(site.router(), "/css/site.css");

    CHECK(response.status == Status::Ok);
    CHECK(response.body == "body {}");
    CHECK(response.headers.get("Content-Type") == "text/css; charset=utf-8");
    CHECK(response.headers.get("X-Content-Type-Options") == "nosniff");
    CHECK_THAT(std::string{response.headers.get("Last-Modified").value_or("")},
               Catch::Matchers::EndsWith(" GMT"));
}

TEST_CASE("StaticFiles serves a directory's index file", "[static]") {
    const Site site;
    const Router router = site.router();

    CHECK(get(router, "/").body == "<h1>home</h1>");
    CHECK(get(router, "/docs/").body == "<h1>docs</h1>");
    CHECK(get(router, "/docs/").headers.get("Content-Type") == "text/html; charset=utf-8");
}

TEST_CASE("StaticFiles redirects a directory without a trailing slash", "[static]") {
    const Site site;
    const Router router = site.router();

    const Response response = get(router, "/docs");
    CHECK(response.status == Status::MovedPermanently);
    CHECK(response.headers.get("Location") == "/docs/");

    SECTION("a path starting with // can't redirect to another host") {
        // A browser reads "//docs/" as the host "docs": an open redirect.
        CHECK(get(router, "//docs").headers.get("Location") == "/docs/");
        CHECK(get(router, "///docs").headers.get("Location") == "/docs/");
    }

    SECTION("the Location is percent-encoded and keeps the query") {
        site.dir.make_directory("www/my docs");
        Request request;
        request.path = "/my docs";
        request.target = "/my%20docs?lang=en";
        request.query = "lang=en";
        CHECK(router.handle(request).headers.get("Location") == "/my%20docs/?lang=en");
    }
}

TEST_CASE("StaticFiles answers 404 for what it won't or can't serve", "[static]") {
    const Site site;
    const Router router = site.router();

    CHECK(get(router, "/missing.html").status == Status::NotFound);
    CHECK(get(router, "/empty/").status == Status::NotFound);        // No index, no listing.
    CHECK(get(router, "/css/site.css/").status == Status::NotFound); // A file isn't a directory.
    CHECK(get(router, "/.env").status == Status::NotFound);          // Hidden.
    CHECK(get(router, "/css/.hidden/x").status == Status::NotFound); // Hidden directory.
}

TEST_CASE("StaticFiles can serve hidden files when allowed", "[static]") {
    const Site site;
    const Router router = site.router({.serve_hidden = true});
    CHECK(get(router, "/.env").status == Status::Ok);
    CHECK(get(router, "/css/.hidden/x").body == "hidden");
}

namespace {

/// Bytes that differ from piece to piece, so a piece out of order shows.
std::string patterned(std::size_t size) {
    std::string out(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<char>('a' + ((i / 1000) % 26));
    }
    return out;
}

} // namespace

TEST_CASE("StaticFiles streams a large file with its size", "[static][chunked]") {
    const Site site;
    constexpr std::size_t piece = std::size_t{256} * 1024;
    const std::string content = patterned((3 * piece) + 123);
    site.dir.write("www/big.bin", content);

    const Response response = get(site.router(), "/big.bin");
    REQUIRE(response.status == Status::Ok);
    REQUIRE(response.stream);
    CHECK(response.body.empty());
    CHECK(response.stream_size == content.size());
    CHECK(response.headers.get("Content-Type") == "application/octet-stream");
    CHECK(response.headers.contains("ETag"));

    std::string streamed;
    std::size_t pieces = 0;
    while (const auto next = response.stream()) {
        CHECK(next->size() <= piece); // Memory per response stays at one piece.
        streamed += *next;
        ++pieces;
    }
    CHECK(pieces == 4);
    CHECK(streamed == content);

    SECTION("a file of exactly one piece is still read whole") {
        site.dir.write("www/one.bin", content.substr(0, piece));
        const Response whole = get(site.router(), "/one.bin");
        CHECK_FALSE(whole.stream);
        CHECK(whole.body.size() == piece);
    }
}

TEST_CASE("StaticFiles fails a stream whose file shrinks while it is sent", "[static][chunked]") {
    const Site site;
    const std::string content = patterned(std::size_t{600} * 1024);
    site.dir.write("www/big.bin", content);

    const Response response = get(site.router(), "/big.bin");
    REQUIRE(response.stream);
    static_cast<void>(response.stream()); // The first piece.
    std::filesystem::resize_file(site.root / "big.bin", 100);
    CHECK_THROWS(response.stream());
}

TEST_CASE("StaticFiles refuses files over the size limit", "[static]") {
    const Site site;
    CHECK(get(site.router({.max_file_size = 3}), "/css/site.css").status ==
          Status::InternalServerError);
}

namespace {

/// A GET for `path` with the given Range (and If-Range, if not empty).
Response get_range(const Router& router, std::string path, std::string range,
                   std::string if_range = "") {
    Request request;
    request.method = Method::Get;
    request.target = path;
    request.path = std::move(path);
    request.headers.add("Range", std::move(range));
    if (!if_range.empty()) {
        request.headers.add("If-Range", std::move(if_range));
    }
    return router.handle(request);
}

} // namespace

TEST_CASE("StaticFiles serves a byte range with 206", "[static][range]") {
    const Site site;
    const Router router = site.router();

    const Response whole = get(router, "/css/site.css");
    CHECK(whole.headers.get("Accept-Ranges") == "bytes"); // Ranges are offered.

    const Response part = get_range(router, "/css/site.css", "bytes=2-4");
    CHECK(part.status == Status::PartialContent);
    CHECK(part.body == "dy ");
    CHECK(part.headers.get("Content-Range") == "bytes 2-4/7");
    CHECK(part.headers.get("Content-Type") == "text/css; charset=utf-8");
    CHECK(part.headers.get("ETag") == whole.headers.get("ETag"));

    CHECK(get_range(router, "/css/site.css", "bytes=-2").body == "{}");
    CHECK(get_range(router, "/css/site.css", "bytes=5-").body == "{}");
}

TEST_CASE("StaticFiles answers 416 for a range past the end", "[static][range]") {
    const Site site;
    const Response response = get_range(site.router(), "/css/site.css", "bytes=7-");
    CHECK(response.status == Status::RangeNotSatisfiable);
    CHECK(response.headers.get("Content-Range") == "bytes */7");
}

TEST_CASE("StaticFiles sends the whole file when the range can't be used", "[static][range]") {
    const Site site;
    const Router router = site.router();
    const std::string etag{get(router, "/css/site.css").headers.get("ETag").value_or("")};

    SECTION("If-Range names the current version: the part") {
        CHECK(get_range(router, "/css/site.css", "bytes=0-3", etag).status ==
              Status::PartialContent);
    }
    SECTION("If-Range names another version: all of it") {
        const Response response = get_range(router, "/css/site.css", "bytes=0-3", R"("old")");
        CHECK(response.status == Status::Ok);
        CHECK(response.body == "body {}");
    }
    SECTION("several ranges, or a malformed one") {
        CHECK(get_range(router, "/css/site.css", "bytes=0-1,3-4").status == Status::Ok);
        CHECK(get_range(router, "/css/site.css", "bytes=4-1").status == Status::Ok);
    }
    SECTION("HEAD ignores Range") {
        Request request;
        request.method = Method::Head;
        request.target = request.path = "/css/site.css";
        request.headers.add("Range", "bytes=0-3");
        CHECK(router.handle(request).status == Status::Ok);
    }
    SECTION("a precondition fails first") {
        Request request;
        request.method = Method::Get;
        request.target = request.path = "/css/site.css";
        request.headers.add("Range", "bytes=0-3");
        request.headers.add("If-None-Match", etag);
        CHECK(router.handle(request).status == Status::NotModified);
    }
}

TEST_CASE("StaticFiles streams a large range from its offset", "[static][range]") {
    const Site site;
    constexpr std::size_t piece = std::size_t{256} * 1024;
    const std::string content = patterned(3 * piece);
    site.dir.write("www/big.bin", content);

    const std::uint64_t first = piece + 17;
    const std::uint64_t last = (3 * piece) - 2;
    const Response response =
        get_range(site.router(), "/big.bin", std::format("bytes={}-{}", first, last));
    REQUIRE(response.status == Status::PartialContent);
    REQUIRE(response.stream);
    CHECK(response.stream_size == last - first + 1);
    std::string streamed;
    while (const auto next = response.stream()) {
        streamed += *next;
    }
    CHECK(streamed == content.substr(first, last - first + 1));
}

TEST_CASE("StaticFiles works for HEAD through the GET route", "[static]") {
    const Site site;
    const Response response = get(site.router(), "/css/site.css", Method::Head);

    CHECK(response.status == Status::Ok);
    CHECK(response.headers.get("Content-Type") == "text/css; charset=utf-8");
}

// ---- Conditional requests ---------------------------------------------------

namespace {

Response conditional_get(const Router& router, std::string path, std::string header,
                         std::string value, Method method = Method::Get) {
    Request request;
    request.method = method;
    request.target = path;
    request.path = std::move(path);
    request.headers.set(std::move(header), std::move(value));
    return router.handle(request);
}

std::string etag_of(const Response& response) {
    return std::string{response.headers.get("ETag").value_or("")};
}

} // namespace

TEST_CASE("StaticFiles sends a strong ETag that changes with the file", "[static][conditional]") {
    const Site site;
    const Router router = site.router();
    const std::string etag = etag_of(get(router, "/css/site.css"));
    CHECK_THAT(etag, Catch::Matchers::Matches(R"("[0-9a-f]+-[0-9a-f]+")"));
    CHECK(etag_of(get(router, "/css/site.css")) == etag); // Stable while unchanged.

    SECTION("a different size") {
        site.dir.write("www/css/site.css", "body { margin: 0 }");
        CHECK(etag_of(get(router, "/css/site.css")) != etag);
    }
    SECTION("the same size, rewritten later") {
        const auto file = site.root / "css" / "site.css";
        const auto before = std::filesystem::last_write_time(file);
        site.dir.write("www/css/site.css", "body {;}");
        std::filesystem::last_write_time(file, before + std::chrono::milliseconds{1});
        CHECK(etag_of(get(router, "/css/site.css")) != etag);
    }
}

TEST_CASE("StaticFiles answers 304 to a matching If-None-Match", "[static][conditional]") {
    const Site site;
    const Router router = site.router();
    const Response full = get(router, "/css/site.css");

    const Response response =
        conditional_get(router, "/css/site.css", "If-None-Match", etag_of(full));
    CHECK(response.status == Status::NotModified);
    CHECK(response.body.empty());
    CHECK(response.headers.get("ETag") == full.headers.get("ETag"));
    CHECK(response.headers.get("Last-Modified") == full.headers.get("Last-Modified"));

    CHECK(conditional_get(router, "/css/site.css", "If-None-Match", "\"other\"").status ==
          Status::Ok);
    CHECK(conditional_get(router, "/css/site.css", "If-None-Match", etag_of(full), Method::Head)
              .status == Status::NotModified);
}

TEST_CASE("StaticFiles answers 304 to an If-Modified-Since no earlier than the file",
          "[static][conditional]") {
    const Site site;
    const Router router = site.router();
    const std::string last_modified{
        get(router, "/css/site.css").headers.get("Last-Modified").value_or("")};

    CHECK(conditional_get(router, "/css/site.css", "If-Modified-Since", last_modified).status ==
          Status::NotModified);
    CHECK(conditional_get(router, "/css/site.css", "If-Modified-Since",
                          "Thu, 01 Jan 1970 00:00:00 GMT")
              .status == Status::Ok);
}

TEST_CASE("StaticFiles revalidates a directory's index file", "[static][conditional]") {
    const Site site;
    const Router router = site.router();
    const std::string etag = etag_of(get(router, "/docs/"));

    CHECK(conditional_get(router, "/docs/", "If-None-Match", etag).status == Status::NotModified);
    // A different file has a different tag.
    CHECK(conditional_get(router, "/", "If-None-Match", etag).status == Status::Ok);
}

TEST_CASE("StaticFiles answers 412 when If-Match doesn't hold", "[static][conditional]") {
    const Site site;
    const Router router = site.router();
    const std::string etag = etag_of(get(router, "/index.html"));

    CHECK(conditional_get(router, "/index.html", "If-Match", etag).status == Status::Ok);
    CHECK(conditional_get(router, "/index.html", "If-Match", "\"stale\"").status ==
          Status::PreconditionFailed);
}

TEST_CASE("StaticFiles never sends a Last-Modified in the future", "[static][conditional]") {
    // RFC 9110: an origin server's Last-Modified can't be later than its Date.
    const Site site;
    const auto file = site.root / "css" / "site.css";
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() +
                                               std::chrono::hours{24});

    const auto last_modified = http::parse_http_date(
        get(site.router(), "/css/site.css").headers.get("Last-Modified").value_or(""));
    REQUIRE(last_modified);
    CHECK(last_modified.value_or(std::chrono::sys_seconds::max()) <=
          std::chrono::system_clock::now());
}

// ---- Directory listings ------------------------------------------------------

namespace {

/// The body's text from `from` up to `to`, to check the order of rows.
bool appears_before(const std::string& body, std::string_view first, std::string_view second) {
    const auto a = body.find(first);
    const auto b = body.find(second);
    return a != std::string::npos && b != std::string::npos && a < b;
}

} // namespace

TEST_CASE("StaticFiles lists a directory without an index when asked", "[static][listing]") {
    const Site site;
    site.dir.write("www/files/b.txt", "12345");
    site.dir.write("www/files/a.txt", "1");
    site.dir.make_directory("www/files/sub");
    const Router router = site.router({.directory_listing = true});

    const Response response = get(router, "/files/");
    CHECK(response.status == Status::Ok);
    CHECK(response.headers.get("Content-Type") == "text/html; charset=utf-8");
    CHECK_THAT(response.body,
               Catch::Matchers::ContainsSubstring("<title>Index of /files/</title>"));
    CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring(R"(<a href="../">../</a>)"));
    CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring(R"(<a href="./sub/">sub/</a>)"));
    CHECK_THAT(response.body, Catch::Matchers::ContainsSubstring(
                                  R"(<a href="./b.txt">b.txt</a></td><td class="size">5</td>)"));
    // Directories first, then names in order.
    CHECK(appears_before(response.body, "sub/", "a.txt"));
    CHECK(appears_before(response.body, "a.txt", "b.txt"));

    SECTION("a directory with an index is still served its index") {
        CHECK(get(router, "/docs/").body == "<h1>docs</h1>");
    }
    SECTION("the root has no parent link") {
        site.dir.make_directory("www2");
        Router root_router;
        root_router.get("/{path...}",
                        StaticFiles{site.dir.path() / "www2", {.directory_listing = true}});
        CHECK_THAT(get(root_router, "/").body,
                   !Catch::Matchers::ContainsSubstring(R"(href="../")"));
    }
    SECTION("without a trailing slash, the usual redirect") {
        CHECK(get(router, "/files").status == Status::MovedPermanently);
    }
    SECTION("HEAD works through the GET route") {
        CHECK(get(router, "/files/", Method::Head).status == Status::Ok);
    }
}

TEST_CASE("StaticFiles doesn't list directories by default", "[static][listing]") {
    const Site site;
    CHECK(get(site.router(), "/empty/").status == Status::NotFound);
}

TEST_CASE("A listing shows only what would be served", "[static][listing][security]") {
    const Site site;
    site.dir.write("www/files/visible.txt", "v");
    site.dir.write("www/files/.secret", "s");
    site.dir.symlink(site.dir.path() / "secret.txt", "www/files/escape.txt");
    site.dir.symlink(site.dir.path(), "www/files/up");
    site.dir.symlink(site.root / "css" / "site.css", "www/files/inside.css");

    const std::string body = get(site.router({.directory_listing = true}), "/files/").body;
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring("visible.txt"));
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring("inside.css"));
    CHECK_THAT(body, !Catch::Matchers::ContainsSubstring(".secret"));
    CHECK_THAT(body, !Catch::Matchers::ContainsSubstring("escape.txt"));
    CHECK_THAT(body, !Catch::Matchers::ContainsSubstring("up/"));

    SECTION("hidden names appear when they may be served") {
        CHECK_THAT(
            get(site.router({.serve_hidden = true, .directory_listing = true}), "/files/").body,
            Catch::Matchers::ContainsSubstring(".secret"));
    }
}

TEST_CASE("A listing escapes file names", "[static][listing][security]") {
    const Site site;
    site.dir.write("www/files/<script>alert(1)<\\script>.txt", "x");
    site.dir.write("www/files/a\"b'c&d.txt", "x");
    site.dir.write("www/files/javascript:alert(1)", "x");
    site.dir.write("www/files/100% #1?.txt", "x");

    const Response response = get(site.router({.directory_listing = true}), "/files/");
    const std::string& body = response.body;
    CHECK_THAT(body, !Catch::Matchers::ContainsSubstring("<script>"));
    CHECK_THAT(body,
               Catch::Matchers::ContainsSubstring("&lt;script&gt;alert(1)&lt;\\script&gt;.txt"));
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring(
                         R"(<a href="./a%22b%27c%26d.txt">a&quot;b&#39;c&amp;d.txt</a>)"));
    // The "./" keeps "javascript:" from being read as a URL scheme.
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring(R"(href="./javascript%3Aalert%281%29")"));
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring(R"(href="./100%25%20%231%3F.txt")"));
    CHECK(response.headers.get("Content-Security-Policy") ==
          "default-src 'none'; style-src 'unsafe-inline'");
}

TEST_CASE("A listing escapes the directory's own path", "[static][listing][security]") {
    const Site site;
    site.dir.make_directory("www/<b>");
    const std::string body = get(site.router({.directory_listing = true}), "/<b>/").body;
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring("Index of /&lt;b&gt;/"));
    CHECK_THAT(body, !Catch::Matchers::ContainsSubstring("<b>"));
}

TEST_CASE("A listing stops at max_listing_entries", "[static][listing]") {
    const Site site;
    for (const char* name : {"a", "b", "c", "d"}) {
        site.dir.write(std::string{"www/files/"} + name, "x");
    }
    const std::string body =
        get(site.router({.directory_listing = true, .max_listing_entries = 2}), "/files/").body;
    CHECK_THAT(body, Catch::Matchers::ContainsSubstring("Only the first 2 entries are shown."));
    std::size_t rows = 0;
    for (auto pos = body.find("<a href=\"./"); pos != std::string::npos;
         pos = body.find("<a href=\"./", pos + 1)) {
        ++rows;
    }
    CHECK(rows == 2);
}

// ---- Staying inside the root ------------------------------------------------

TEST_CASE("StaticFiles refuses '..' segments", "[static][security]") {
    const Site site;
    const Router router = site.router();

    // These reach the handler as decoded paths, e.g. from "/%2e%2e/secret.txt"
    // or a client that doesn't normalize "..".
    CHECK(get(router, "/../secret.txt").status == Status::Forbidden);
    CHECK(get(router, "/css/../../secret.txt").status == Status::Forbidden);
    CHECK(get(router, "/css/..").status == Status::Forbidden);
}

TEST_CASE("StaticFiles refuses names containing a NUL byte", "[static][security]") {
    // Found by fuzzing. A NUL ends the name as far as the OS is concerned, so
    // without this check "/index.html\0.txt" served index.html, and
    // "/\0anything" redirected to the root directory. Over HTTP the parser
    // already refuses "%00" (400); this covers other callers.
    const Site site;
    const Router router = site.router();

    const std::string nul(1, '\0');
    CHECK(get(router, "/index.html" + nul + ".txt").status == Status::NotFound);
    CHECK(get(router, "/" + nul + "anything").status == Status::NotFound);
    CHECK(get(router, "/docs" + nul + "/").status == Status::NotFound);
}

TEST_CASE("StaticFiles ignores empty and '.' segments", "[static][security]") {
    const Site site;
    const Router router = site.router();

    CHECK(get(router, "/./css/./site.css").body == "body {}");
    CHECK(get(router, "/css//site.css").body == "body {}");
}

TEST_CASE("StaticFiles refuses symbolic links that leave the root", "[static][security]") {
    const Site site;
    site.dir.symlink(site.dir.path() / "secret.txt", "www/escape.txt");
    site.dir.symlink(site.dir.path(), "www/up");
    site.dir.symlink(site.root / "css" / "site.css", "www/inside.css");

    const Router router = site.router();
    CHECK(get(router, "/escape.txt").status == Status::Forbidden);
    CHECK(get(router, "/up/secret.txt").status == Status::Forbidden);
    CHECK(get(router, "/inside.css").body == "body {}");
}

TEST_CASE("StaticFiles doesn't treat a sibling with a common prefix as inside the root",
          "[static][security]") {
    const Site site;
    site.dir.write("www2/other.txt", "not part of the site");
    site.dir.symlink(site.dir.path() / "www2" / "other.txt", "www/sibling.txt");

    CHECK(get(site.router(), "/sibling.txt").status == Status::Forbidden);
}

// ---- Construction -----------------------------------------------------------

TEST_CASE("StaticFiles requires an existing directory", "[static]") {
    const Site site;

    CHECK_THROWS_AS(StaticFiles{site.dir.path() / "nope"}, std::filesystem::filesystem_error);
    CHECK_THROWS_AS(StaticFiles{site.dir.path() / "secret.txt"}, std::invalid_argument);
}
