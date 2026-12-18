#include "http/middleware.hpp"
#include "http/router.hpp"
#include "support/gunzip.hpp"

#include <catch2/catch_get_random_seed.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <cstddef>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using http::accepts_encoding;
using http::CompressionOptions;
using http::Method;
using http::Request;
using http::Response;
using http::Router;
using http::Status;
using http::test::gunzip;

namespace {

Request make_request(std::vector<std::pair<std::string, std::string>> headers = {},
                     std::string path = "/") {
    Request request;
    request.method = Method::Get;
    request.target = path;
    request.path = std::move(path);
    for (auto& [name, value] : headers) {
        request.headers.add(std::move(name), std::move(value));
    }
    return request;
}

bool accepts(std::string_view accept_encoding) {
    return accepts_encoding(make_request({{"Accept-Encoding", std::string{accept_encoding}}}),
                            "gzip");
}

/// Compressible text: the same sentence many times.
std::string repetitive(std::size_t size) {
    std::string out;
    while (out.size() < size) {
        out += "The quick brown fox jumps over the lazy dog. ";
    }
    out.resize(size);
    return out;
}

/// Bytes gzip can't shrink.
std::string random_bytes(std::size_t size) {
    std::mt19937 generator{Catch::getSeed()}; // Replayable with --rng-seed.
    std::uniform_int_distribution<int> byte{0, 255};
    std::string out(size, '\0');
    for (char& c : out) {
        c = static_cast<char>(byte(generator));
    }
    return out;
}

/// A router whose one route returns `response`, behind compression().
Router compressing(Response response, CompressionOptions options = {}) {
    Router router;
    router.use(http::compression(std::move(options)));
    router.get("/", [response = std::move(response)](const Request&) { return response; });
    return router;
}

std::vector<std::pair<std::string, std::string>> gzip_ok() {
    return {{"Accept-Encoding", "gzip"}};
}

} // namespace

// ---- Accept-Encoding -----------------------------------------------------------

TEST_CASE("accepts_encoding reads Accept-Encoding", "[compression]") {
    CHECK_FALSE(accepts_encoding(make_request(), "gzip")); // No header: no coding.
    CHECK(accepts("gzip"));
    CHECK(accepts("GZip"));
    CHECK(accepts("deflate, gzip, br"));
    CHECK(accepts("x-gzip"));
    CHECK(accepts("*"));
    CHECK(accepts("br;q=1.0, *;q=0.5"));
    CHECK(accepts("gzip;q=0.001"));
    CHECK(accepts("gzip ; q=1"));
    CHECK_FALSE(accepts(""));
    CHECK_FALSE(accepts("identity"));
    CHECK_FALSE(accepts("br, deflate"));
    CHECK_FALSE(accepts("gzipped"));
}

TEST_CASE("accepts_encoding honours q=0, and a listed coding over *", "[compression]") {
    CHECK_FALSE(accepts("gzip;q=0"));
    CHECK_FALSE(accepts("gzip;q=0.000"));
    CHECK_FALSE(accepts("*;q=0"));
    CHECK_FALSE(accepts("gzip;q=0, *")); // The explicit refusal wins.
    CHECK(accepts("gzip, *;q=0"));       // And the explicit acceptance.
    CHECK(accepts("x-gzip;q=0, gzip"));  // Either name accepting is enough.
}

TEST_CASE("accepts_encoding ignores malformed elements", "[compression]") {
    for (const std::string_view value : {"gzip;q=2", "gzip;q=1.5", "gzip;q=0.0001", "gzip;q=",
                                         "gzip;q=.5", "gzip;q=a", "gzip;level=1", "gzip;q=0.5x"}) {
        CAPTURE(value);
        CHECK_FALSE(accepts(value));
    }
    CHECK(accepts(",, gzip ,"));
    CHECK(accepts("gzip;q=2, *")); // The malformed element is skipped, "*" still counts.
}

TEST_CASE("accepts_encoding combines repeated headers", "[compression]") {
    CHECK(accepts_encoding(make_request({{"Accept-Encoding", "br"}, {"Accept-Encoding", "gzip"}}),
                           "gzip"));
}

// ---- What is compressed --------------------------------------------------------

TEST_CASE("compression gzips a large text body for a client that accepts it", "[compression]") {
    const std::string body = repetitive(10'000);
    const Router router = compressing(Response::text(Status::Ok, body));

    const Response response = router.handle(make_request(gzip_ok()));
    CHECK(response.status == Status::Ok);
    CHECK(response.headers.get("Content-Encoding") == "gzip");
    CHECK(response.headers.get("Vary") == "Accept-Encoding");
    CHECK(response.headers.get("Content-Type") == "text/plain; charset=utf-8");
    CHECK(response.body.size() < body.size() / 10);
    CHECK(gunzip(response.body) == body);

    SECTION("and leaves it alone for one that doesn't, saying it varies") {
        const Response plain = router.handle(make_request());
        CHECK_FALSE(plain.headers.contains("Content-Encoding"));
        CHECK(plain.headers.get("Vary") == "Accept-Encoding");
        CHECK(plain.body == body);
    }
}

TEST_CASE("compression honours the level", "[compression]") {
    const int level = GENERATE(1, 6, 9);
    CAPTURE(level);
    const std::string body = repetitive(5000);
    const Response response = compressing(Response::text(Status::Ok, body), {.level = level})
                                  .handle(make_request(gzip_ok()));
    CHECK(gunzip(response.body) == body);
}

TEST_CASE("compression refuses a level outside 1-9", "[compression]") {
    CHECK_THROWS_AS(http::compression({.level = 0}), std::invalid_argument);
    CHECK_THROWS_AS(http::compression({.level = 10}), std::invalid_argument);
}

TEST_CASE("compression chooses by media type", "[compression]") {
    const auto encoded = [](std::string content_type, CompressionOptions options = {}) {
        Response response = Response::text(Status::Ok, repetitive(2000));
        response.headers.set("Content-Type", std::move(content_type));
        return compressing(std::move(response), std::move(options))
            .handle(make_request(gzip_ok()))
            .headers.contains("Content-Encoding");
    };
    CHECK(encoded("text/html"));
    CHECK(encoded("TEXT/CSS; charset=utf-8"));
    CHECK(encoded("application/json"));
    CHECK(encoded("application/problem+json"));
    CHECK(encoded("application/atom+xml"));
    CHECK(encoded("image/svg+xml"));
    CHECK_FALSE(encoded("image/png"));
    CHECK_FALSE(encoded("application/zip"));
    CHECK_FALSE(encoded("application/octet-stream"));
    CHECK_FALSE(encoded("text")); // Not "text/..."
    CHECK_FALSE(encoded("+json"));
    CHECK_FALSE(encoded(""));
    CHECK(encoded("application/x-custom", {.types = {"application/x-custom"}}));
    CHECK_FALSE(encoded("text/html", {.types = {"application/json"}}));
}

TEST_CASE("compression leaves an uncompressible type without Vary", "[compression]") {
    Response image{.status = Status::Ok, .headers = {}, .body = repetitive(5000)};
    image.headers.set("Content-Type", "image/png");
    const Response response = compressing(std::move(image)).handle(make_request(gzip_ok()));
    CHECK_FALSE(response.headers.contains("Content-Encoding"));
    CHECK_FALSE(response.headers.contains("Vary"));
}

TEST_CASE("compression skips small bodies", "[compression]") {
    const Router router = compressing(Response::text(Status::Ok, repetitive(1023)));
    const Response small = router.handle(make_request(gzip_ok()));
    CHECK_FALSE(small.headers.contains("Content-Encoding"));
    // Sent the same whatever Accept-Encoding says, so nothing varies.
    CHECK_FALSE(small.headers.contains("Vary"));

    const Response at_limit =
        compressing(Response::text(Status::Ok, repetitive(1024))).handle(make_request(gzip_ok()));
    CHECK(at_limit.headers.get("Content-Encoding") == "gzip");
}

TEST_CASE("compression keeps a body that gzip would make bigger", "[compression]") {
    const std::string body = random_bytes(4000);
    const Response response =
        compressing(Response::text(Status::Ok, body)).handle(make_request(gzip_ok()));
    CHECK_FALSE(response.headers.contains("Content-Encoding"));
    CHECK(response.headers.get("Vary") == "Accept-Encoding");
    CHECK(response.body == body);
}

TEST_CASE("compression leaves an already encoded body alone", "[compression]") {
    Response encoded = Response::text(Status::Ok, repetitive(5000));
    encoded.headers.set("Content-Encoding", "br");
    const Response response = compressing(std::move(encoded)).handle(make_request(gzip_ok()));
    CHECK(response.headers.get("Content-Encoding") == "br");
    CHECK(response.body == repetitive(5000));
}

TEST_CASE("compression honours Cache-Control: no-transform", "[compression]") {
    const std::string value =
        GENERATE("no-transform", "public, No-Transform", "max-age=60,no-transform");
    CAPTURE(value);
    Response response = Response::text(Status::Ok, repetitive(5000));
    response.headers.set("Cache-Control", value);
    const Response result = compressing(std::move(response)).handle(make_request(gzip_ok()));
    CHECK_FALSE(result.headers.contains("Content-Encoding"));
}

TEST_CASE("compression leaves responses without a body alone", "[compression]") {
    const Response no_content =
        compressing(Response{.status = Status::NoContent, .headers = {}, .body = {}})
            .handle(make_request(gzip_ok()));
    CHECK_FALSE(no_content.headers.contains("Content-Encoding"));
    CHECK_FALSE(no_content.headers.contains("Vary"));
}

TEST_CASE("compression compresses error pages too", "[compression]") {
    // 404s, 500s and the like are bodies like any other; a large one is
    // worth compressing.
    const Response response = compressing(Response::html(Status::NotFound, repetitive(5000)))
                                  .handle(make_request(gzip_ok()));
    CHECK(response.status == Status::NotFound);
    CHECK(response.headers.get("Content-Encoding") == "gzip");
}

TEST_CASE("compression adds to an existing Vary", "[compression]") {
    Response response = Response::text(Status::Ok, repetitive(5000));
    response.headers.set("Vary", "Origin");
    const Response result = compressing(std::move(response)).handle(make_request(gzip_ok()));
    CHECK(result.headers.get("Vary") == "Origin, Accept-Encoding");
}

// ---- Validators ----------------------------------------------------------------

TEST_CASE("compression makes a strong ETag weak", "[compression][conditional]") {
    Response response = Response::text(Status::Ok, repetitive(5000));
    response.headers.set("ETag", R"("abc")");
    const Router router = compressing(response);
    CHECK(router.handle(make_request(gzip_ok())).headers.get("ETag") == R"(W/"abc")");
    CHECK(router.handle(make_request()).headers.get("ETag") == R"("abc")"); // Not compressed.

    SECTION("and leaves a weak one as it is") {
        response.headers.set("ETag", R"(W/"abc")");
        CHECK(compressing(response).handle(make_request(gzip_ok())).headers.get("ETag") ==
              R"(W/"abc")");
    }
}

TEST_CASE("A 304 carries the validators of the variant the client cached",
          "[compression][conditional]") {
    Response not_modified{.status = Status::NotModified, .headers = {}, .body = {}};
    not_modified.headers.set("ETag", R"("abc")");
    const Router router = compressing(not_modified);

    SECTION("the compressed one") {
        const Response response = router.handle(
            make_request({{"Accept-Encoding", "gzip"}, {"If-None-Match", R"(W/"abc")"}}));
        CHECK(response.headers.get("ETag") == R"(W/"abc")");
        CHECK(response.headers.get("Vary") == "Accept-Encoding");
    }
    SECTION("the uncompressed one") {
        const Response response = router.handle(make_request({{"If-None-Match", R"("abc")"}}));
        CHECK(response.headers.get("ETag") == R"("abc")");
        // Whether its 200 varied is unknown here, and a cache keeps the
        // stored Vary anyway.
        CHECK_FALSE(response.headers.contains("Vary"));
    }
}

// ---- Streamed bodies -----------------------------------------------------------

namespace {

/// Drains `response.stream` into its pieces.
std::vector<std::string> pieces(Response& response) {
    std::vector<std::string> out;
    while (std::optional<std::string> piece = response.stream()) {
        out.push_back(std::move(*piece));
    }
    return out;
}

Response counting_stream(int lines) {
    return Response::streaming(Status::Ok, "text/plain",
                               [lines, line = 0]() mutable -> std::optional<std::string> {
                                   if (line == lines) {
                                       return std::nullopt;
                                   }
                                   return "line " + std::to_string(++line) + "\n";
                               });
}

} // namespace

TEST_CASE("compression gzips a streamed body piece by piece", "[compression][chunked]") {
    Response response = compressing(counting_stream(3)).handle(make_request(gzip_ok()));
    CHECK(response.headers.get("Content-Encoding") == "gzip");
    CHECK(response.headers.get("Vary") == "Accept-Encoding");

    const std::vector<std::string> out = pieces(response);
    REQUIRE(out.size() == 4); // One per piece, then the end of the gzip member.
    std::string all;
    for (const std::string& piece : out) {
        all += piece;
    }
    CHECK(gunzip(all) == "line 1\nline 2\nline 3\n");

    SECTION("each piece can be decoded as soon as it arrives") {
        CHECK(gunzip(out[0], false) == "line 1\n");
        CHECK(gunzip(out[0] + out[1], false) == "line 1\nline 2\n");
        CHECK_FALSE(gunzip(out[0] + out[1]).has_value()); // Not finished yet.
    }
}

TEST_CASE("compression gzips an empty streamed body", "[compression][chunked]") {
    Response response = compressing(counting_stream(0)).handle(make_request(gzip_ok()));
    const std::vector<std::string> out = pieces(response);
    REQUIRE(out.size() == 1);
    CHECK(gunzip(out[0]) == "");
}

TEST_CASE("compression streams small bodies too, whose size isn't known",
          "[compression][chunked]") {
    Response response = compressing(counting_stream(1)).handle(make_request(gzip_ok()));
    CHECK(response.headers.get("Content-Encoding") == "gzip");
}

TEST_CASE("compression judges a stream of known size by its size", "[compression][chunked]") {
    // A large file, streamed with its Content-Length.
    const std::string text(4096, 'a');
    const auto known = [&text](std::size_t size) {
        return Response::streaming(
            Status::Ok, "text/plain",
            [&text, sent = false]() mutable -> std::optional<std::string> {
                return std::exchange(sent, true) ? std::nullopt : std::optional{text};
            },
            size);
    };

    SECTION("large enough: gzipped, and its size is no longer known") {
        Response response = compressing(known(text.size())).handle(make_request(gzip_ok()));
        CHECK(response.headers.get("Content-Encoding") == "gzip");
        CHECK_FALSE(response.stream_size.has_value());
        std::string all;
        for (const std::string& piece : pieces(response)) {
            all += piece;
        }
        CHECK(gunzip(all) == text);
    }
    SECTION("below the minimum size: left alone, like a small whole body") {
        CompressionOptions options;
        options.min_size = 8192;
        const Response response =
            compressing(known(text.size()), options).handle(make_request(gzip_ok()));
        CHECK_FALSE(response.headers.contains("Content-Encoding"));
        CHECK(response.stream_size == text.size());
    }
}

TEST_CASE("compression leaves partial content alone", "[compression][range]") {
    // Content-Range counts bytes of the uncompressed representation.
    Response part = Response::text(Status::PartialContent, std::string(4096, 'a'));
    part.headers.set("Content-Range", "bytes 0-4095/10000");
    const Response response = compressing(part).handle(make_request(gzip_ok()));
    CHECK_FALSE(response.headers.contains("Content-Encoding"));
    CHECK(response.body == std::string(4096, 'a'));
}

TEST_CASE("compression stops offering ranges for what it gzips", "[compression][range]") {
    Response whole = Response::text(Status::Ok, std::string(4096, 'a'));
    whole.headers.set("Accept-Ranges", "bytes");
    const Router router = compressing(whole);
    CHECK_FALSE(router.handle(make_request(gzip_ok())).headers.contains("Accept-Ranges"));
    CHECK(router.handle(make_request()).headers.get("Accept-Ranges") == "bytes");
}

TEST_CASE("compression leaves a stream alone for a client without gzip", "[compression][chunked]") {
    Response response = compressing(counting_stream(2)).handle(make_request());
    CHECK_FALSE(response.headers.contains("Content-Encoding"));
    CHECK(pieces(response) == std::vector<std::string>{"line 1\n", "line 2\n"});
}
