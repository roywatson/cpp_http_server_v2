#include "http/response.hpp"
#include "http/status.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstddef>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using http::Response;
using http::serialize;
using http::serialize_head;
using http::Status;

namespace {

/// A response with a fixed Date header, so serialized output is deterministic.
Response dated(Response response) {
    response.headers.set("Date", "Sun, 06 Nov 1994 08:49:37 GMT");
    return response;
}

} // namespace

TEST_CASE("Status codes have their standard reason phrases", "[status]") {
    CHECK(http::code(Status::NotFound) == 404);
    CHECK(http::reason_phrase(Status::Ok) == "OK");
    CHECK(http::reason_phrase(Status::MethodNotAllowed) == "Method Not Allowed");
    CHECK(http::reason_phrase(Status::HttpVersionNotSupported) == "HTTP Version Not Supported");
    CHECK(http::reason_phrase(static_cast<Status>(299)).empty());
}

TEST_CASE("Only some statuses allow a body", "[status]") {
    CHECK(http::allows_body(Status::Ok));
    CHECK(http::allows_body(Status::NotFound));
    CHECK_FALSE(http::allows_body(Status::NoContent));
    CHECK_FALSE(http::allows_body(Status::NotModified));
    CHECK_FALSE(http::allows_body(static_cast<Status>(100)));
}

TEST_CASE("Response factories set the body and Content-Type", "[response]") {
    const Response text = Response::text(Status::Ok, "hi");
    CHECK(text.status == Status::Ok);
    CHECK(text.body == "hi");
    CHECK(text.headers.get("Content-Type") == "text/plain; charset=utf-8");

    CHECK(Response::html(Status::Ok, "<p>").headers.get("Content-Type") ==
          "text/html; charset=utf-8");
    CHECK(Response::json(Status::Created, "{}").headers.get("Content-Type") == "application/json");

    const Response error = Response::error(Status::NotFound);
    CHECK(error.status == Status::NotFound);
    CHECK(error.body == "404 Not Found\n");
}

TEST_CASE("serialize writes the status line, headers and body", "[response]") {
    const Response response = dated(Response::text(Status::Ok, "Hello"));

    CHECK(serialize(response) == "HTTP/1.1 200 OK\r\n"
                                 "Content-Type: text/plain; charset=utf-8\r\n"
                                 "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                                 "Content-Length: 5\r\n"
                                 "\r\n"
                                 "Hello");
}

TEST_CASE("serialize_head omits the body but keeps its Content-Length", "[response]") {
    const Response response = dated(Response::text(Status::Ok, "Hello"));

    const std::string head = serialize_head(response);
    CHECK(head.ends_with("Content-Length: 5\r\n\r\n"));
    CHECK(serialize(response) == head + "Hello");
}

TEST_CASE("serialize computes Content-Length itself", "[response]") {
    Response response = dated(Response::text(Status::Ok, "four"));
    response.headers.add("Content-Length", "999");

    const std::string out = serialize(response);
    CHECK_THAT(out, Catch::Matchers::ContainsSubstring("Content-Length: 4\r\n"));
    CHECK_THAT(out, !Catch::Matchers::ContainsSubstring("999"));
}

TEST_CASE("serialize omits the body for statuses that can't have one", "[response]") {
    Response response = dated(Response{.status = Status::NoContent, .headers = {}, .body = "x"});

    CHECK(serialize(response) == "HTTP/1.1 204 No Content\r\n"
                                 "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                                 "\r\n");
}

TEST_CASE("serialize adds a Date header when there is none", "[response]") {
    const std::string out = serialize(Response::text(Status::Ok, ""));

    CHECK_THAT(out, Catch::Matchers::Matches(
                        R"([\s\S]*\r\nDate: [A-Z][a-z]{2}, \d{2} [A-Z][a-z]{2} \d{4} )"
                        R"(\d{2}:\d{2}:\d{2} GMT\r\n[\s\S]*)"));
}

TEST_CASE("serialize rejects header injection", "[response]") {
    SECTION("CRLF in a value") {
        Response response = Response::text(Status::Found, "");
        response.headers.set("Location", "/next\r\nSet-Cookie: stolen=1");
        CHECK_THROWS_AS(serialize(response), std::invalid_argument);
    }
    SECTION("invalid header name") {
        Response response = Response::text(Status::Ok, "");
        response.headers.set("Bad Name", "x");
        CHECK_THROWS_AS(serialize(response), std::invalid_argument);
    }
}

// ---- Streamed bodies and framing --------------------------------------------

namespace {

/// A stream that produces `pieces` in turn, then ends.
http::BodyStream pieces_of(std::vector<std::string> pieces) {
    return [pieces = std::move(pieces),
            next = std::size_t{0}]() mutable -> std::optional<std::string> {
        if (next == pieces.size()) {
            return std::nullopt;
        }
        return pieces[next++];
    };
}

} // namespace

TEST_CASE("encode_chunk frames data with its size in hex", "[response][chunked]") {
    CHECK(http::encode_chunk("hello") == "5\r\nhello\r\n");
    CHECK(http::encode_chunk(std::string(26, 'x')) == "1a\r\n" + std::string(26, 'x') + "\r\n");
    CHECK(http::last_chunk == "0\r\n\r\n");
}

TEST_CASE("A streamed response is serialized chunked", "[response][chunked]") {
    const Response response =
        dated(Response::streaming(Status::Ok, "text/plain", pieces_of({"Hello", "", ", world"})));

    // The empty piece is skipped: an empty chunk would end the body.
    CHECK(serialize(response) == "HTTP/1.1 200 OK\r\n"
                                 "Content-Type: text/plain\r\n"
                                 "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                                 "Transfer-Encoding: chunked\r\n"
                                 "\r\n"
                                 "5\r\nHello\r\n7\r\n, world\r\n0\r\n\r\n");
}

TEST_CASE("A streamed response of known size is serialized with Content-Length",
          "[response][chunked]") {
    const Response response = dated(
        Response::streaming(Status::Ok, "text/plain", pieces_of({"Hello", "", ", world"}), 12));
    CHECK(http::default_framing(response) == http::Framing::ContentLength);
    CHECK(serialize(response) == "HTTP/1.1 200 OK\r\n"
                                 "Content-Type: text/plain\r\n"
                                 "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                                 "Content-Length: 12\r\n"
                                 "\r\n"
                                 "Hello, world");

    SECTION("a stream of another size than declared is an error") {
        CHECK_THROWS_AS(
            serialize(Response::streaming(Status::Ok, "text/plain", pieces_of({"Hello"}), 6)),
            std::length_error);
        CHECK_THROWS_AS(
            serialize(Response::streaming(Status::Ok, "text/plain", pieces_of({"Hello"}), 4)),
            std::length_error);
    }
}

TEST_CASE("serialize_head writes the framing it is asked for", "[response][chunked]") {
    const Response response = dated(Response::text(Status::Ok, "Hello"));
    using http::Framing;

    CHECK_THAT(serialize_head(response, Framing::ContentLength),
               Catch::Matchers::ContainsSubstring("Content-Length: 5\r\n"));

    const std::string chunked = serialize_head(response, Framing::Chunked);
    CHECK_THAT(chunked, Catch::Matchers::ContainsSubstring("Transfer-Encoding: chunked\r\n"));
    CHECK_THAT(chunked, !Catch::Matchers::ContainsSubstring("Content-Length"));

    const std::string close_delimited = serialize_head(response, Framing::CloseDelimited);
    CHECK_THAT(close_delimited, !Catch::Matchers::ContainsSubstring("Content-Length"));
    CHECK_THAT(close_delimited, !Catch::Matchers::ContainsSubstring("Transfer-Encoding"));
}

TEST_CASE("The serializer ignores framing headers set by a handler", "[response][chunked]") {
    // A handler can't make the response's framing disagree with its body.
    Response response = dated(Response::text(Status::Ok, "Hello"));
    response.headers.set("Transfer-Encoding", "chunked");
    response.headers.set("Content-Length", "1000");

    CHECK(serialize(response) == "HTTP/1.1 200 OK\r\n"
                                 "Content-Type: text/plain; charset=utf-8\r\n"
                                 "Date: Sun, 06 Nov 1994 08:49:37 GMT\r\n"
                                 "Content-Length: 5\r\n"
                                 "\r\n"
                                 "Hello");
}
