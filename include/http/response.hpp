#pragma once

#include "http/headers.hpp"
#include "http/http_date.hpp" // format_http_date(), used with responses
#include "http/status.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace http {

/// Produces a response body a piece at a time: each call returns the next
/// piece, and nullopt once the body is complete. Empty pieces are skipped.
///
/// It is called on a server thread while the response is being sent, after
/// the status line and headers have gone out. So it should produce each
/// piece promptly: while it runs, it holds a worker (thread pool) or its
/// event loop. If it throws, the server closes the connection without
/// finishing the body, which the client sees as an incomplete response.
using BodyStream = std::function<std::optional<std::string>()>;

struct Response {
    Status status{Status::Ok};
    Headers headers;
    /// The whole body, for a response whose length is known up front.
    std::string body;
    /// A body produced while it is sent, piece by piece: one too large to
    /// hold in memory (a big file), or whose length isn't known up front
    /// (generated output, a long listing). Takes the place of `body` when
    /// set. Unless `stream_size` is set, the server sends it with chunked
    /// transfer coding, or, to an HTTP/1.0 client, as data ended by
    /// closing the connection.
    BodyStream stream = nullptr;
    /// The exact length of `stream`'s body, if known. It is then sent with
    /// Content-Length rather than chunked, so HEAD can report it and an
    /// HTTP/1.0 client can keep the connection. The stream must produce
    /// exactly this many bytes: otherwise the server abandons the
    /// connection, as when a stream throws. Middleware that changes a
    /// streamed body's length must reset it.
    std::optional<std::uint64_t> stream_size = std::nullopt;

    /// A response with a `text/plain; charset=utf-8` body.
    [[nodiscard]] static Response text(Status status, std::string body);

    /// A response with a `text/html; charset=utf-8` body.
    [[nodiscard]] static Response html(Status status, std::string body);

    /// A response with an `application/json` body. The body isn't validated.
    [[nodiscard]] static Response json(Status status, std::string body);

    /// A plain-text response whose body is the status line, e.g. "404 Not Found".
    [[nodiscard]] static Response error(Status status);

    /// A response whose body comes from `stream`, with the given
    /// Content-Type, and `size` bytes long if that is known.
    [[nodiscard]] static Response streaming(Status status, std::string content_type,
                                            BodyStream stream,
                                            std::optional<std::uint64_t> size = std::nullopt);
};

/// How a serialized response tells the client where its body ends.
enum class Framing {
    /// Content-Length: the size of `body`, or `stream_size` for a stream.
    ContentLength,
    /// Transfer-Encoding: chunked, for a streamed body of unknown size
    /// (HTTP/1.1).
    Chunked,
    /// Neither: the body ends when the connection closes (a streamed body
    /// sent to an HTTP/1.0 client, which doesn't understand chunked).
    CloseDelimited,
};

/// The framing serialize_head() uses by default: Chunked for a streamed
/// body of unknown size, ContentLength otherwise.
[[nodiscard]] Framing default_framing(const Response& response) noexcept;

/// Serializes the status line and header section, ending with the blank line.
///
/// The serializer owns message framing:
/// - Content-Length and Transfer-Encoding set by the handler are ignored.
///   The serializer writes whichever `framing` calls for: Content-Length
///   computed from the body, or "Transfer-Encoding: chunked", or neither.
///   Both are omitted for statuses that can't have a body.
/// - A Date header is added if the response doesn't already have one.
///
/// Throws std::invalid_argument if a header name isn't a valid token or a
/// value contains CR, LF or another control character. That stops a header
/// value built from user input from injecting extra headers or a second
/// response.
[[nodiscard]] std::string serialize_head(const Response& response, Framing framing);

/// serialize_head() with default_framing().
[[nodiscard]] std::string serialize_head(const Response& response);

/// serialize_head() plus the body, if the status allows one. A streamed
/// body is run to its end, and sent chunked unless its size is known.
/// Throws std::length_error if a stream of known size produces another
/// number of bytes. For a response to HEAD, send serialize_head() alone.
[[nodiscard]] std::string serialize(const Response& response);

/// One chunk of a chunked body: the size in hex, CRLF, the data, CRLF.
/// `data` must not be empty: an empty chunk ends the body.
[[nodiscard]] std::string encode_chunk(std::string_view data);

/// The last chunk and the end of a chunked body (with no trailers).
inline constexpr std::string_view last_chunk = "0\r\n\r\n";

} // namespace http
