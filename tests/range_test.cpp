#include "http/range.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

using http::ByteRange;
using http::EntityTag;
using http::evaluate_range;
using http::Method;
using http::parse_range;
using http::RangeAnswer;
using http::RangeNotSatisfiable;
using http::Request;
using http::Validators;
using http::WholeRepresentation;

namespace {

constexpr std::uint64_t size = 1000;

RangeAnswer range(std::uint64_t first, std::uint64_t last) {
    return ByteRange{.first = first, .last = last};
}

const RangeAnswer whole = WholeRepresentation{};
const RangeAnswer unsatisfiable = RangeNotSatisfiable{};

constexpr std::chrono::sys_seconds modified{std::chrono::seconds{784111777}};

Validators current() {
    return {.etag = EntityTag{.opaque = "v2", .weak = false}, .last_modified = modified};
}

Request get(std::vector<std::pair<std::string, std::string>> headers, Method method = Method::Get) {
    Request request;
    request.method = method;
    for (auto& [name, value] : headers) {
        request.headers.add(std::move(name), std::move(value));
    }
    return request;
}

} // namespace

TEST_CASE("parse_range reads the three forms of a byte range", "[range]") {
    CHECK(parse_range("bytes=0-499", size) == range(0, 499));
    CHECK(parse_range("bytes=500-", size) == range(500, 999)); // To the end.
    CHECK(parse_range("bytes=-100", size) == range(900, 999)); // The last 100.
    CHECK(parse_range("bytes=999-999", size) == range(999, 999));
    CHECK(parse_range(" Bytes = 0-0 ", size) == whole);   // No spaces around "=".
    CHECK(parse_range("BYTES=0-0", size) == range(0, 0)); // The unit is case-insensitive.
}

TEST_CASE("parse_range trims ranges to the representation", "[range]") {
    CHECK(parse_range("bytes=900-5000", size) == range(900, 999));
    CHECK(parse_range("bytes=-5000", size) == range(0, 999)); // Longer than it: all of it.
    CHECK(parse_range("bytes=0-18446744073709551615", size) == range(0, 999));
}

TEST_CASE("parse_range answers 416 when no range is satisfiable", "[range]") {
    CHECK(parse_range("bytes=1000-", size) == unsatisfiable);
    CHECK(parse_range("bytes=1000-2000", size) == unsatisfiable);
    CHECK(parse_range("bytes=-0", size) == unsatisfiable);
    CHECK(parse_range("bytes=1000-,2000-", size) == unsatisfiable);
}

TEST_CASE("parse_range takes the one satisfiable range of several", "[range]") {
    CHECK(parse_range("bytes=0-9, 5000-", size) == range(0, 9));
    CHECK(parse_range("bytes=,0-9,", size) == range(0, 9)); // Empty elements are skipped.
}

TEST_CASE("parse_range sends the whole representation when it can't do better", "[range]") {
    SECTION("several satisfiable ranges, which would need multipart/byteranges") {
        CHECK(parse_range("bytes=0-9,20-29", size) == whole);
    }
    SECTION("malformed or unsupported: the header is ignored") {
        for (const char* value :
             {"", "bytes", "bytes=", "bytes=,", "items=0-9", "bytes=abc", "bytes=9-0", "bytes=-",
              "bytes=0-9;", "bytes=--1", "bytes=+1-2", "bytes=0x1-2", "bytes=1-2-3",
              "bytes=0-99999999999999999999", "bytes=0-9,junk"}) {
            CAPTURE(value);
            CHECK(parse_range(value, size) == whole);
        }
    }
    SECTION("an empty representation") {
        CHECK(parse_range("bytes=0-", 0) == whole);
        CHECK(parse_range("bytes=-10", 0) == whole);
    }
    SECTION("too many ranges") {
        std::string many = "bytes=1000-";
        for (int i = 0; i < 100; ++i) {
            many += ",1000-";
        }
        CHECK(parse_range(many, size) == whole);
    }
}

TEST_CASE("ByteRange formats its Content-Range", "[range]") {
    const ByteRange r{.first = 0, .last = 499};
    CHECK(r.length() == 500);
    CHECK(r.content_range(1234) == "bytes 0-499/1234");
}

TEST_CASE("evaluate_range applies Range to GET only", "[range]") {
    CHECK(evaluate_range(get({{"Range", "bytes=0-9"}}), size, current()) == range(0, 9));
    CHECK(evaluate_range(get({}), size, current()) == whole);
    CHECK(evaluate_range(get({{"Range", "bytes=0-9"}}, Method::Head), size, current()) == whole);
    CHECK(evaluate_range(get({{"Range", "bytes=0-9"}}, Method::Post), size, current()) == whole);
    // Range can't be repeated, so two of them are ignored.
    CHECK(evaluate_range(get({{"Range", "bytes=0-9"}, {"Range", "bytes=0-9"}}), size, current()) ==
          whole);
}

TEST_CASE("evaluate_range honours If-Range", "[range]") {
    const auto with = [](std::string if_range) {
        return evaluate_range(get({{"Range", "bytes=0-9"}, {"If-Range", std::move(if_range)}}),
                              size, current());
    };
    SECTION("an entity tag, compared strongly") {
        CHECK(with(R"("v2")") == range(0, 9));
        CHECK(with(R"("v1")") == whole);   // Changed since: send it all.
        CHECK(with(R"(W/"v2")") == whole); // Weak tags never match.
    }
    SECTION("a date, which must match Last-Modified exactly") {
        CHECK(with("Sun, 06 Nov 1994 08:49:37 GMT") == range(0, 9));
        CHECK(with("Sun, 06 Nov 1994 08:49:38 GMT") == whole);
        CHECK(with("Mon, 07 Nov 1994 08:49:37 GMT") == whole);
    }
    SECTION("garbage, or no validator to compare with") {
        CHECK(with("yesterday") == whole);
        CHECK(evaluate_range(get({{"Range", "bytes=0-9"}, {"If-Range", R"("v2")"}}), size,
                             Validators{}) == whole);
    }
}
