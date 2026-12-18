#include "http/request_parser.hpp"

#include <catch2/catch_get_random_seed.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using http::Method;
using http::ParseError;
using http::ParserLimits;
using http::ParseStatus;
using http::Request;
using http::RequestParser;
using http::Version;

namespace {

/// The end state of feeding a whole input to a parser.
struct Outcome {
    ParseStatus status{ParseStatus::NeedMore};
    std::optional<ParseError> error;
    Request request;
    std::string leftover; ///< Bytes still in the caller's buffer at the end.

    friend bool operator==(const Outcome&, const Outcome&) = default;
};

/// Feeds `parts` one at a time into a caller-owned buffer, the way a
/// connection would after each read, and stops at the first non-NeedMore
/// status.
Outcome parse_parts(const std::vector<std::string_view>& parts, ParserLimits limits = {}) {
    RequestParser parser{limits};
    std::string buffer;
    Outcome outcome;

    for (const std::string_view part : parts) {
        buffer.append(part);
        const auto result = parser.parse(buffer);
        REQUIRE(result.consumed <= buffer.size());
        buffer.erase(0, result.consumed);
        outcome.status = result.status;
        if (result.status != ParseStatus::NeedMore) {
            break;
        }
    }

    outcome.error = parser.error();
    if (outcome.status == ParseStatus::Complete) {
        outcome.request = parser.take_request();
    }
    outcome.leftover = buffer;
    return outcome;
}

Outcome parse_whole(std::string_view input, ParserLimits limits = {}) {
    return parse_parts({input}, limits);
}

/// Splits `input` into chunks of `size` bytes (the last may be shorter).
std::vector<std::string_view> chunks_of(std::string_view input, std::size_t size) {
    std::vector<std::string_view> chunks;
    for (std::size_t pos = 0; pos < input.size(); pos += size) {
        chunks.push_back(input.substr(pos, size));
    }
    return chunks;
}

Request complete_request(std::string_view input, ParserLimits limits = {}) {
    Outcome outcome = parse_whole(input, limits);
    INFO("input: " << input);
    REQUIRE(outcome.status == ParseStatus::Complete);
    return std::move(outcome.request);
}

std::optional<ParseError> error_for(std::string_view input, ParserLimits limits = {}) {
    const Outcome outcome = parse_whole(input, limits);
    return outcome.status == ParseStatus::Error ? outcome.error : std::nullopt;
}

constexpr std::array<std::string_view, 6> valid_requests{
    "GET / HTTP/1.1\r\nHost: example.com\r\n\r\n",
    "GET /search?q=a+b&n=10 HTTP/1.1\r\nHost: x\r\nAccept: */*\r\nUser-Agent: test\r\n\r\n",
    "POST /submit HTTP/1.1\r\nHost: x\r\nContent-Type: text/plain\r\nContent-Length: 11\r\n\r\n"
    "hello world",
    "PUT /a%20b HTTP/1.0\r\nContent-Length: 3\r\n\r\nabc",
    "\r\nOPTIONS * HTTP/1.1\nHost: x\n\n",
    "POST /upload HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
    "5;ext=1\r\nhello\r\n6\r\n world\r\n0\r\nChecksum: abc\r\n\r\n",
};

/// A chunked POST with `body` as its chunked body (from the chunk sizes on).
std::string chunked_post(std::string_view body, std::string_view transfer_encoding = "chunked") {
    return std::string{"POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: "} +
           std::string{transfer_encoding} + "\r\n\r\n" + std::string{body};
}

} // namespace

// ---- Valid requests ---------------------------------------------------------

TEST_CASE("Parser parses a simple GET request", "[parser]") {
    const Request request = complete_request("GET /index.html HTTP/1.1\r\n"
                                             "Host: example.com\r\n"
                                             "Accept: text/html\r\n"
                                             "\r\n");

    CHECK(request.method == Method::Get);
    CHECK(request.target == "/index.html");
    CHECK(request.path == "/index.html");
    CHECK(request.query.empty());
    CHECK(request.version == Version::Http11);
    CHECK(request.headers.size() == 2);
    CHECK(request.headers.get("host") == "example.com");
    CHECK(request.headers.get("accept") == "text/html");
    CHECK(request.body.empty());
}

TEST_CASE("Parser reads a body framed by Content-Length", "[parser]") {
    const Request request = complete_request("POST /api HTTP/1.1\r\n"
                                             "Host: x\r\n"
                                             "Content-Length: 13\r\n"
                                             "\r\n"
                                             "{\"key\": true}");

    CHECK(request.method == Method::Post);
    CHECK(request.body == "{\"key\": true}");
}

TEST_CASE("Parser decodes the path and keeps the raw target and query", "[parser]") {
    const Request request = complete_request("GET /files/my%20doc.txt?v=1%202 HTTP/1.1\r\n"
                                             "Host: x\r\n\r\n");

    CHECK(request.target == "/files/my%20doc.txt?v=1%202");
    CHECK(request.path == "/files/my doc.txt");
    CHECK(request.query == "v=1%202");
}

TEST_CASE("Parser trims whitespace around header values", "[parser]") {
    const Request request = complete_request("GET / HTTP/1.1\r\n"
                                             "Host: x\r\n"
                                             "X-Padded: \t  value with  inner spaces \t\r\n"
                                             "X-Empty:\r\n"
                                             "\r\n");

    CHECK(request.headers.get("X-Padded") == "value with  inner spaces");
    CHECK(request.headers.get("X-Empty") == "");
}

TEST_CASE("Parser accepts the absolute and asterisk request-target forms", "[parser]") {
    SECTION("absolute-form") {
        const Request request = complete_request(
            "GET http://example.com/a/b?c=d HTTP/1.1\r\nHost: example.com\r\n\r\n");
        CHECK(request.path == "/a/b");
        CHECK(request.query == "c=d");
    }
    SECTION("absolute-form: the target's host replaces Host") {
        // RFC 9112, section 3.2.2: Host is ignored. Otherwise handlers and
        // a proxy in front could disagree about which host was asked for.
        const Request request = complete_request(
            "GET http://internal.example:8080/admin HTTP/1.1\r\nHost: public.example\r\n\r\n");
        CHECK(request.headers.get("Host") == "internal.example:8080");
        CHECK(request.headers.count("Host") == 1);
        CHECK(complete_request("GET http://[::1]:80/ HTTP/1.1\r\nHost: x\r\n\r\n")
                  .headers.get("Host") == "[::1]:80");
        // Origin-form leaves Host alone.
        CHECK(complete_request("GET /a HTTP/1.1\r\nHost: x\r\n\r\n").headers.get("Host") == "x");
    }
    SECTION("absolute-form needs a plain host") {
        CHECK(error_for("GET http:///a HTTP/1.1\r\nHost: x\r\n\r\n") == ParseError::BadRequest);
        // Userinfo can disguise the real host: "http://trusted.example@evil.example/".
        CHECK(error_for("GET http://a@b.example/ HTTP/1.1\r\nHost: x\r\n\r\n") ==
              ParseError::BadRequest);
        CHECK(error_for("GET http://a\"b/ HTTP/1.1\r\nHost: x\r\n\r\n") == ParseError::BadRequest);
        // Host is still required in HTTP/1.1.
        CHECK(error_for("GET http://example.com/ HTTP/1.1\r\n\r\n") == ParseError::BadRequest);
    }
    SECTION("absolute-form without a path means '/'") {
        CHECK(complete_request("GET http://example.com HTTP/1.1\r\nHost: x\r\n\r\n").path == "/");
        const Request request =
            complete_request("GET HTTPS://example.com?x HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(request.path == "/");
        CHECK(request.query == "x");
    }
    SECTION("asterisk-form with OPTIONS") {
        const Request request = complete_request("OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n");
        CHECK(request.method == Method::Options);
        CHECK(request.path == "*");
    }
}

TEST_CASE("Parser is lenient where RFC 9112 allows", "[parser]") {
    SECTION("empty lines before the request line are ignored") {
        CHECK(complete_request("\r\n\r\nGET / HTTP/1.1\r\nHost: x\r\n\r\n").path == "/");
    }
    SECTION("bare LF line endings are accepted") {
        CHECK(complete_request("GET / HTTP/1.1\nHost: x\n\n").path == "/");
    }
    SECTION("HTTP/1.0 doesn't require Host") {
        CHECK(complete_request("GET / HTTP/1.0\r\n\r\n").version == Version::Http10);
    }
    SECTION("identical repeated Content-Length fields are accepted") {
        CHECK(complete_request("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n"
                               "Content-Length: 2\r\n\r\nok")
                  .body == "ok");
    }
}

// ---- Incremental parsing ----------------------------------------------------

TEST_CASE("Parser gives the same result however the input is split", "[parser][incremental]") {
    const std::string_view input = GENERATE(from_range(valid_requests));
    CAPTURE(input);
    const Outcome expected = parse_whole(input);
    REQUIRE(expected.status == ParseStatus::Complete);

    SECTION("split in two at every position") {
        for (std::size_t split = 0; split <= input.size(); ++split) {
            CAPTURE(split);
            CHECK(parse_parts({input.substr(0, split), input.substr(split)}) == expected);
        }
    }

    SECTION("fed in small chunks") {
        for (const std::size_t size : std::array<std::size_t, 5>{1, 2, 3, 5, 7}) {
            CAPTURE(size);
            CHECK(parse_parts(chunks_of(input, size)) == expected);
        }
    }
}

TEST_CASE("Parser reports NeedMore until the request is complete", "[parser][incremental]") {
    RequestParser parser;

    auto result = parser.parse("GET / HTTP/1.1\r\nHo");
    CHECK(result.status == ParseStatus::NeedMore);
    CHECK(result.consumed == 16); // The request line is consumed; the partial header isn't.

    result = parser.parse("Host: x\r\n\r\n");
    CHECK(result.status == ParseStatus::Complete);
    CHECK(result.consumed == 11);
}

TEST_CASE("Parser leaves pipelined requests in the buffer", "[parser][incremental]") {
    std::string buffer = "GET /first HTTP/1.1\r\nHost: x\r\n\r\n"
                         "POST /second HTTP/1.1\r\nHost: x\r\nContent-Length: 2\r\n\r\nhi"
                         "GET /thi";
    RequestParser parser;

    auto result = parser.parse(buffer);
    REQUIRE(result.status == ParseStatus::Complete);
    buffer.erase(0, result.consumed);
    CHECK(parser.take_request().path == "/first");

    result = parser.parse(buffer);
    REQUIRE(result.status == ParseStatus::Complete);
    buffer.erase(0, result.consumed);
    const Request second = parser.take_request();
    CHECK(second.path == "/second");
    CHECK(second.body == "hi");

    result = parser.parse(buffer);
    CHECK(result.status == ParseStatus::NeedMore);
    CHECK(buffer == "GET /thi");
}

TEST_CASE("Parser asks once for 100 Continue when a client expects it", "[parser]") {
    RequestParser parser;
    SECTION("headers complete, the body still to come") {
        const std::string_view headers =
            "POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-Continue\r\nContent-Length: 4\r\n\r\n";
        auto result = parser.parse(headers);
        REQUIRE(result.status == ParseStatus::NeedMore);
        CHECK(parser.take_continue());
        CHECK_FALSE(parser.take_continue()); // Once.
        result = parser.parse(std::string{headers.substr(result.consumed)} + "data");
        REQUIRE(result.status == ParseStatus::Complete);
        CHECK(parser.take_request().body == "data");
        CHECK_FALSE(parser.take_continue());
    }
    SECTION("a chunked body") {
        static_cast<void>(parser.parse("POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"
                                       "Transfer-Encoding: chunked\r\n\r\n"));
        CHECK(parser.take_continue());
    }
    SECTION("not before the headers are complete") {
        static_cast<void>(parser.parse("POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"));
        CHECK_FALSE(parser.take_continue());
    }
    SECTION("not when the body has already arrived") {
        CHECK(parser
                  .parse("POST /up HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"
                         "Content-Length: 2\r\n\r\nhi")
                  .status == ParseStatus::Complete);
        CHECK_FALSE(parser.take_continue());
    }
    SECTION("not without a body") {
        static_cast<void>(
            parser.parse("GET / HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n\r\n"));
        CHECK_FALSE(parser.take_continue());
    }
    SECTION("not for HTTP/1.0, which has no 100 Continue") {
        static_cast<void>(parser.parse("POST /up HTTP/1.0\r\nExpect: 100-continue\r\n"
                                       "Content-Length: 4\r\n\r\n"));
        CHECK_FALSE(parser.take_continue());
    }
    SECTION("not for other expectations") {
        static_cast<void>(parser.parse("POST /up HTTP/1.1\r\nHost: x\r\nExpect: something\r\n"
                                       "Content-Length: 4\r\n\r\n"));
        CHECK_FALSE(parser.take_continue());
    }
}

TEST_CASE("Parser stays in its final state until reset", "[parser][incremental]") {
    RequestParser parser;
    REQUIRE(parser.parse("BAD\r\n").status == ParseStatus::Error);

    const auto result = parser.parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
    CHECK(result.status == ParseStatus::Error);
    CHECK(result.consumed == 0);

    parser.reset();
    CHECK_FALSE(parser.error());
    CHECK(parser.parse("GET / HTTP/1.1\r\nHost: x\r\n\r\n").status == ParseStatus::Complete);
}

// ---- Malformed and unsupported requests -------------------------------------

namespace {

struct ErrorCase {
    std::string_view description;
    std::string_view input;
    ParseError expected;
};

constexpr std::array error_cases{
    // Request line syntax.
    ErrorCase{"no spaces", "GET\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"missing version", "GET /\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"double space", "GET  / HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"space in target", "GET /a b HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"invalid method token", "G(T / HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"NUL in request line", std::string_view{"GET /\0 HTTP/1.1\r\n\r\n", 19},
              ParseError::BadRequest},
    ErrorCase{"bare CR in request line", "GET /\r HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"non-ASCII in target", "GET /caf\xC3\xA9 HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"fragment in target", "GET /a#b HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"relative target", "GET a/b HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"query-only target", "GET ?x HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"asterisk without OPTIONS", "GET * HTTP/1.1\r\nHost: x\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"empty authority", "GET http:///a HTTP/1.1\r\nHost: x\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"bad percent escape", "GET /%zz HTTP/1.1\r\nHost: x\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"encoded NUL in path", "GET /a%00b HTTP/1.1\r\nHost: x\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"too many leading empty lines", "\r\n\r\n\r\n\r\n\r\nGET / HTTP/1.1\r\n\r\n",
              ParseError::BadRequest},

    // Version.
    ErrorCase{"lowercase protocol", "GET / http/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"short version", "GET / HTTP/1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"multi-digit version", "GET / HTTP/1.10\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"HTTP/2.0", "GET / HTTP/2.0\r\n\r\n", ParseError::VersionNotSupported},
    ErrorCase{"HTTP/0.9", "GET / HTTP/0.9\r\n\r\n", ParseError::VersionNotSupported},

    // Methods.
    ErrorCase{"unknown method", "BREW /pot HTTP/1.1\r\nHost: x\r\n\r\n",
              ParseError::NotImplemented},
    ErrorCase{"lowercase method", "get / HTTP/1.1\r\nHost: x\r\n\r\n", ParseError::NotImplemented},
    ErrorCase{"CONNECT", "CONNECT example.com:443 HTTP/1.1\r\nHost: x\r\n\r\n",
              ParseError::NotImplemented},

    // Header syntax.
    ErrorCase{"header without colon", "GET / HTTP/1.1\r\nHost x\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"empty header name", "GET / HTTP/1.1\r\nHost: x\r\n: v\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"space before colon", "GET / HTTP/1.1\r\nHost : x\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"obs-fold continuation", "GET / HTTP/1.1\r\nHost: x\r\nX-A: 1\r\n  2\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"control character in value", "GET / HTTP/1.1\r\nHost: x\r\nX-A: a\x01z\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"bare CR in value", "GET / HTTP/1.1\r\nHost: x\r\nX-A: a\rb\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"DEL in value", "GET / HTTP/1.1\r\nHost: x\r\nX-A: a\x7F\r\n\r\n",
              ParseError::BadRequest},

    // Host.
    ErrorCase{"HTTP/1.1 without Host", "GET / HTTP/1.1\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"duplicate Host", "GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n",
              ParseError::BadRequest},

    // Body framing.
    ErrorCase{"a transfer coding other than chunked",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunked over another coding",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
              ParseError::NotImplemented},
    ErrorCase{"chunked not last",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked, gzip\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunked twice",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
              "Transfer-Encoding: chunked\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"empty Transfer-Encoding",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: ,\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"chunked with parameters",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked;q=1\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"Transfer-Encoding in HTTP/1.0",
              "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"Transfer-Encoding with Content-Length",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n"
              "Content-Length: 5\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"non-numeric Content-Length",
              "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: abc\r\n\r\n", ParseError::BadRequest},
    ErrorCase{"negative Content-Length", "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: -1\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"signed Content-Length", "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: +1\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"empty Content-Length", "POST / HTTP/1.1\r\nHost: x\r\nContent-Length:\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"Content-Length list", "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1, 1\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"overflowing Content-Length",
              "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 99999999999999999999999\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"conflicting Content-Length",
              "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n",
              ParseError::BadRequest},

    // Chunked framing. Lines must end in CRLF, and extensions must be well-formed.
    ErrorCase{"non-hex chunk size",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked"
              "\r\n\r\nzz\r\n",
              ParseError::BadRequest},
    ErrorCase{"empty chunk size",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked"
              "\r\n\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"0x prefix",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked"
              "\r\n\r\n0x5\r\nhello\r\n",
              ParseError::BadRequest},
    ErrorCase{"signed chunk size",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked"
              "\r\n\r\n+5\r\nhello\r\n",
              ParseError::BadRequest},
    ErrorCase{"space inside the chunk size",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5 5\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunk size ending in a bare LF",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\nhello\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunk data longer than its size",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello!\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunk data ending in a bare LF",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\n0\r\n",
              ParseError::BadRequest},
    ErrorCase{"chunk data ending in a bare CR",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r0\r\n",
              ParseError::BadRequest},
    ErrorCase{"extension without a name",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;\r\n",
              ParseError::BadRequest},
    ErrorCase{"extension without a value",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;a=\r\n",
              ParseError::BadRequest},
    ErrorCase{"unterminated quoted extension",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;a=\"b\r\n",
              ParseError::BadRequest},
    ErrorCase{"CR inside an extension",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n5;a\rb\r\n",
              ParseError::BadRequest},
    ErrorCase{"malformed trailer",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0\r\nnot a field\r\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"trailer ending in a bare LF",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
              "0\r\nX: 1\n\r\n",
              ParseError::BadRequest},
    ErrorCase{"body ending in a bare LF",
              "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\n",
              ParseError::BadRequest},
};

} // namespace

TEST_CASE("Parser rejects malformed and unsupported requests", "[parser][errors]") {
    const ErrorCase& c = GENERATE(from_range(error_cases));
    CAPTURE(c.description, c.input);

    CHECK(error_for(c.input) == c.expected);

    // Every error must be detected the same way when the input arrives byte by byte.
    const Outcome byte_by_byte = parse_parts(chunks_of(c.input, 1));
    CHECK(byte_by_byte.status == ParseStatus::Error);
    CHECK(byte_by_byte.error == c.expected);
}

TEST_CASE("ParseError maps to the matching HTTP status", "[parser][errors]") {
    using http::Status;
    using http::status_for;

    CHECK(status_for(ParseError::BadRequest) == Status::BadRequest);
    CHECK(status_for(ParseError::PayloadTooLarge) == Status::ContentTooLarge);
    CHECK(status_for(ParseError::UriTooLong) == Status::UriTooLong);
    CHECK(status_for(ParseError::HeaderFieldsTooLarge) == Status::RequestHeaderFieldsTooLarge);
    CHECK(status_for(ParseError::NotImplemented) == Status::NotImplemented);
    CHECK(status_for(ParseError::VersionNotSupported) == Status::HttpVersionNotSupported);
}

// ---- Limits -----------------------------------------------------------------

TEST_CASE("Parser enforces its size limits", "[parser][limits]") {
    SECTION("request line") {
        const ParserLimits limits{.max_request_line = 32};
        CHECK(complete_request("GET /0123456789 HTTP/1.1\r\nHost: x\r\n\r\n", limits).path ==
              "/0123456789");
        CHECK(error_for("GET /0123456789012345678901234 HTTP/1.1\r\n", limits) ==
              ParseError::UriTooLong);
    }

    SECTION("request line limit applies before the line is complete") {
        const ParserLimits limits{.max_request_line = 32};
        const std::string endless(100, 'a');
        CHECK(error_for("GET /" + endless, limits) == ParseError::UriTooLong);
    }

    SECTION("header bytes") {
        const ParserLimits limits{.max_header_bytes = 40};
        CHECK(error_for("GET / HTTP/1.1\r\nHost: x\r\nX-Long: " + std::string(40, 'v') + "\r\n\r\n",
                        limits) == ParseError::HeaderFieldsTooLarge);
    }

    SECTION("header bytes limit applies before the line is complete") {
        const ParserLimits limits{.max_header_bytes = 40};
        CHECK(error_for("GET / HTTP/1.1\r\nX-Long: " + std::string(100, 'v'), limits) ==
              ParseError::HeaderFieldsTooLarge);
    }

    SECTION("header count") {
        const ParserLimits limits{.max_header_count = 3};
        CHECK(complete_request("GET / HTTP/1.1\r\nHost: x\r\nA: 1\r\nB: 2\r\n\r\n", limits)
                  .headers.size() == 3);
        CHECK(error_for("GET / HTTP/1.1\r\nHost: x\r\nA: 1\r\nB: 2\r\nC: 3\r\n\r\n", limits) ==
              ParseError::HeaderFieldsTooLarge);
    }

    SECTION("body size is checked from Content-Length, before the body arrives") {
        const ParserLimits limits{.max_body_bytes = 10};
        CHECK(complete_request("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n0123456789",
                               limits)
                  .body.size() == 10);
        CHECK(error_for("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n", limits) ==
              ParseError::PayloadTooLarge);
    }
}

// ---- Chunked bodies -----------------------------------------------------------

TEST_CASE("Parser decodes a chunked body", "[parser][chunked]") {
    const Request request =
        complete_request(chunked_post("5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n"));

    CHECK(request.body == "hello world");
    // Decoded as RFC 9112 describes: framed by Content-Length from here on.
    CHECK_FALSE(request.headers.contains("Transfer-Encoding"));
    CHECK(request.headers.get("Content-Length") == "11");
    CHECK(request.trailers.empty());
}

TEST_CASE("Parser accepts the variations chunked framing allows", "[parser][chunked]") {
    SECTION("hex sizes in either case, with leading zeros") {
        CHECK(complete_request(chunked_post("000A\r\n0123456789\r\nb\r\n0123456789a\r\n"
                                            "0000\r\n\r\n"))
                  .body == "01234567890123456789a");
    }
    SECTION("chunk extensions, which are ignored") {
        CHECK(complete_request(chunked_post("5;name=value;flag ; q=\"a \\\" b\"\r\nhello\r\n"
                                            "0;last\r\n\r\n"))
                  .body == "hello");
    }
    SECTION("the coding name in any case, in a list with empty elements") {
        CHECK(complete_request(chunked_post("2\r\nhi\r\n0\r\n\r\n", ", CHUNKED")).body == "hi");
    }
    SECTION("an empty body") {
        const Request request = complete_request(chunked_post("0\r\n\r\n"));
        CHECK(request.body.empty());
        CHECK(request.headers.get("Content-Length") == "0");
    }
}

TEST_CASE("Parser keeps trailer fields apart from the headers", "[parser][chunked]") {
    const Request request = complete_request(
        chunked_post("2\r\nhi\r\n0\r\nChecksum: abc\r\nContent-Length: 999\r\n\r\n"));

    CHECK(request.trailers.get("Checksum") == "abc");
    CHECK(request.trailers.size() == 2);
    // A trailer can't change framing or routing.
    CHECK_FALSE(request.headers.contains("Checksum"));
    CHECK(request.headers.get("Content-Length") == "2");
}

TEST_CASE("Parser decodes a chunked body the same however it is split",
          "[parser][chunked][incremental]") {
    const std::string input =
        chunked_post("5;a=\"x\"\r\nhello\r\n6\r\n world\r\n0\r\nT: 1\r\n\r\n") +
        "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    const Outcome whole = parse_whole(input);
    REQUIRE(whole.status == ParseStatus::Complete);
    CHECK(whole.request.body == "hello world");
    CHECK(whole.leftover == "GET /next HTTP/1.1\r\nHost: x\r\n\r\n");

    for (std::size_t size = 1; size <= 8; ++size) {
        CAPTURE(size);
        // parse_parts() stops feeding at the first complete request, so only
        // the request itself is compared, not what is left over.
        const Outcome split = parse_parts(chunks_of(input, size));
        CHECK(split.status == ParseStatus::Complete);
        CHECK(split.request == whole.request);
    }
}

TEST_CASE("Parser enforces limits on chunked bodies", "[parser][chunked][limits]") {
    SECTION("the decoded body, checked at each chunk size before its data arrives") {
        const ParserLimits limits{.max_body_bytes = 10};
        CHECK(complete_request(chunked_post("5\r\n01234\r\n5\r\n56789\r\n0\r\n\r\n"), limits)
                  .body.size() == 10);
        CHECK(error_for(chunked_post("b\r\n"), limits) == ParseError::PayloadTooLarge);
        CHECK(error_for(chunked_post("5\r\n01234\r\n6\r\n"), limits) ==
              ParseError::PayloadTooLarge);
    }
    SECTION("a huge chunk size is refused without overflowing") {
        CHECK(error_for(chunked_post("FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF1\r\n")) ==
              ParseError::PayloadTooLarge);
    }
    SECTION("the chunk-size line, even before it is complete") {
        const ParserLimits limits{.max_chunk_line = 16};
        CHECK(complete_request(chunked_post("2;abcdefghij\r\nhi\r\n0\r\n\r\n"), limits).body ==
              "hi");
        CHECK(error_for(chunked_post("2;abcdefghijklm\r\n"), limits) == ParseError::BadRequest);
        CHECK(error_for(chunked_post("2;" + std::string(100, 'a')), limits) ==
              ParseError::BadRequest);
    }
    SECTION("trailers share the header limits") {
        const ParserLimits count_limit{.max_header_count = 3};
        CHECK(complete_request(chunked_post("0\r\nA: 1\r\n\r\n"), count_limit).trailers.size() ==
              1);
        CHECK(error_for(chunked_post("0\r\nA: 1\r\nB: 2\r\n\r\n"), count_limit) ==
              ParseError::HeaderFieldsTooLarge);

        const ParserLimits bytes_limit{.max_header_bytes = 64};
        CHECK(error_for(chunked_post("0\r\nX: " + std::string(100, 'v')), bytes_limit) ==
              ParseError::HeaderFieldsTooLarge);
    }
    SECTION("a line that is too long and malformed gets the same error however it arrives") {
        // Found by fuzzing: the whole line, ending in a bare LF, got 400 for
        // the LF, while the same bytes in pieces got 431 for the length.
        const ParserLimits limits{.max_header_bytes = 64};
        const std::string input = chunked_post("0\r\nX: " + std::string(100, 'v') + "\n");
        CHECK(error_for(input, limits) == ParseError::HeaderFieldsTooLarge);
        CHECK(parse_parts(chunks_of(input, 1), limits).error == ParseError::HeaderFieldsTooLarge);

        const ParserLimits chunk_limits{.max_chunk_line = 16};
        const std::string long_size = chunked_post("2;" + std::string(30, 'a') + "\n");
        CHECK(error_for(long_size, chunk_limits) == ParseError::BadRequest);
        CHECK(parse_parts(chunks_of(long_size, 1), chunk_limits).error == ParseError::BadRequest);
    }
}

// ---- Randomized robustness checks -------------------------------------------
//
// These aren't a substitute for real fuzzing (see fuzz/), but together with
// the sanitizer presets they catch crashes, out-of-bounds reads and
// differences between incremental and one-shot parsing. The seed comes from
// Catch2, so a failure can be reproduced with --rng-seed.

namespace {

/// Splits `input` at random points, the way reads from a socket might.
std::vector<std::string_view> random_chunks(std::string_view input, std::mt19937& rng) {
    std::vector<std::string_view> chunks;
    std::uniform_int_distribution<std::size_t> size_dist{1, 16};
    for (std::size_t pos = 0; pos < input.size();) {
        const std::size_t size = std::min(size_dist(rng), input.size() - pos);
        chunks.push_back(input.substr(pos, size));
        pos += size;
    }
    return chunks;
}

/// Applies a few random byte-level edits: replace, insert or delete.
std::string mutate(std::string_view input, std::mt19937& rng) {
    // Bytes that are significant to the parser are over-represented.
    // The sv literal keeps the bytes after the embedded NUL, which a view
    // made from a plain string literal would stop at.
    using namespace std::string_view_literals;
    constexpr std::string_view interesting = "\r\n :/?%#+-0123456789\t\x00\x7F\xFF"sv;
    static_assert(interesting.back() == '\xFF');

    std::string out{input};
    std::uniform_int_distribution<int> edit_count_dist{1, 4};
    std::uniform_int_distribution<int> kind_dist{0, 2};
    std::uniform_int_distribution<int> byte_dist{0, 255};
    std::bernoulli_distribution use_interesting{0.5};

    const auto random_byte = [&] {
        if (use_interesting(rng)) {
            std::uniform_int_distribution<std::size_t> index{0, interesting.size() - 1};
            return interesting[index(rng)];
        }
        return static_cast<char>(byte_dist(rng));
    };

    for (int edits = edit_count_dist(rng); edits > 0 && !out.empty(); --edits) {
        std::uniform_int_distribution<std::size_t> pos_dist{0, out.size() - 1};
        const std::size_t pos = pos_dist(rng);
        switch (kind_dist(rng)) {
        case 0:
            out[pos] = random_byte();
            break;
        case 1:
            out.insert(out.begin() + static_cast<std::ptrdiff_t>(pos), random_byte());
            break;
        default:
            out.erase(pos, 1);
            break;
        }
    }
    return out;
}

} // namespace

TEST_CASE("Parser handles random mutations of valid requests consistently", "[parser][fuzz]") {
    std::mt19937 rng{Catch::getSeed()};

    for (int i = 0; i < 5000; ++i) {
        const std::string_view original =
            valid_requests.at(static_cast<std::size_t>(i) % valid_requests.size());
        const std::string input = mutate(original, rng);
        CAPTURE(i, input);

        const Outcome whole = parse_whole(input);
        const Outcome chunked = parse_parts(random_chunks(input, rng));

        // Incremental parsing must agree with parsing everything at once,
        // except that a request completing early may leave different leftovers
        // depending on how much input had arrived.
        REQUIRE(chunked.status == whole.status);
        REQUIRE(chunked.error == whole.error);
        REQUIRE(chunked.request == whole.request);
        if (whole.status == ParseStatus::Complete) {
            const auto length = whole.request.headers.get("Content-Length");
            CHECK(whole.request.body.size() == (length ? std::stoul(std::string{*length}) : 0));
        }
    }
}

TEST_CASE("Parser survives random bytes", "[parser][fuzz]") {
    std::mt19937 rng{Catch::getSeed()};
    std::uniform_int_distribution<std::size_t> length_dist{0, 512};
    std::uniform_int_distribution<int> byte_dist{0, 255};

    for (int i = 0; i < 2000; ++i) {
        std::string input(length_dist(rng), '\0');
        std::ranges::generate(input, [&] { return static_cast<char>(byte_dist(rng)); });
        CAPTURE(i);

        const Outcome whole = parse_whole(input);
        const Outcome chunked = parse_parts(random_chunks(input, rng));
        // Random bytes may legitimately still be NeedMore. Whatever the
        // outcome, it mustn't depend on how the input was split.
        REQUIRE(chunked.status == whole.status);
        REQUIRE(chunked.error == whole.error);
        REQUIRE(chunked.request == whole.request);
        CHECK(whole.error.has_value() == (whole.status == ParseStatus::Error));
    }
}
