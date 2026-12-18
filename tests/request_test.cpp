#include "http/headers.hpp"
#include "http/request.hpp"

#include <catch2/catch_test_macros.hpp>

using http::Headers;
using http::Method;
using http::Request;
using http::Version;

TEST_CASE("Methods round-trip through their wire names", "[request]") {
    for (const Method method : {Method::Get, Method::Head, Method::Post, Method::Put,
                                Method::Delete, Method::Patch, Method::Options}) {
        CAPTURE(http::to_string(method));
        CHECK(http::parse_method(http::to_string(method)) == method);
    }
}

TEST_CASE("Method names are case-sensitive", "[request]") {
    CHECK(http::parse_method("GET") == Method::Get);
    CHECK_FALSE(http::parse_method("get"));
    CHECK_FALSE(http::parse_method("BREW"));
    CHECK_FALSE(http::parse_method(""));
}

TEST_CASE("Headers look up names case-insensitively", "[request][headers]") {
    Headers headers;
    headers.add("Content-Type", "text/plain");
    headers.add("X-Tag", "one");
    headers.add("x-tag", "two");

    CHECK(headers.get("content-type") == "text/plain");
    CHECK(headers.get("CONTENT-TYPE") == "text/plain");
    CHECK(headers.contains("X-TAG"));
    CHECK_FALSE(headers.contains("Content-Length"));
    CHECK_FALSE(headers.get("Content-Length"));

    SECTION("duplicates are kept in order, and get() returns the first") {
        CHECK(headers.count("X-Tag") == 2);
        CHECK(headers.get("X-Tag") == "one");
        CHECK(headers.size() == 3);
    }
}

TEST_CASE("Request::keep_alive follows the version's default", "[request]") {
    Request request;

    SECTION("HTTP/1.1 keeps the connection open by default") {
        request.version = Version::Http11;
        CHECK(request.keep_alive());

        request.headers.add("Connection", "close");
        CHECK_FALSE(request.keep_alive());
    }

    SECTION("HTTP/1.0 closes the connection by default") {
        request.version = Version::Http10;
        CHECK_FALSE(request.keep_alive());

        request.headers.add("Connection", "Keep-Alive");
        CHECK(request.keep_alive());
    }

    SECTION("Connection is a comma-separated token list") {
        request.version = Version::Http11;
        request.headers.add("Connection", "Upgrade, CLOSE");
        CHECK_FALSE(request.keep_alive());
    }

    SECTION("the list may be split over several Connection fields") {
        request.version = Version::Http11;
        request.headers.add("Connection", "keep-alive");
        request.headers.add("Connection", "close");
        CHECK_FALSE(request.keep_alive());

        Request old;
        old.version = Version::Http10;
        old.headers.add("Connection", "Upgrade");
        old.headers.add("Connection", "keep-alive");
        CHECK(old.keep_alive());
    }

    SECTION("close wins over keep-alive") {
        request.version = Version::Http10;
        request.headers.add("Connection", "keep-alive, close");
        CHECK_FALSE(request.keep_alive());
    }
}
