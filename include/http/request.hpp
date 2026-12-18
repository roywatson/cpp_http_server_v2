#pragma once

#include "http/headers.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace http {

/// The request methods the server implements. Any other method gets
/// 501 Not Implemented.
enum class Method {
    Get,
    Head,
    Post,
    Put,
    Delete,
    Patch,
    Options,
};

/// The method's name as it appears on the wire, e.g. "GET".
[[nodiscard]] std::string_view to_string(Method method) noexcept;

/// Parses a method name. Method names are case-sensitive, so "get" isn't GET.
[[nodiscard]] std::optional<Method> parse_method(std::string_view name) noexcept;

/// The protocol versions the server speaks.
enum class Version {
    Http10,
    Http11,
    /// HTTP/2 (RFC 9113), with the event loops. Its requests look like
    /// HTTP/1.1's to handlers: the same Request, with lowercase header
    /// names, and a Host header made from the :authority pseudo-header.
    Http2,
};

[[nodiscard]] std::string_view to_string(Version version) noexcept;

struct Request {
    Method method{Method::Get};

    /// The request-target exactly as received, e.g. "/a%20b?x=1".
    std::string target;

    /// The percent-decoded path, e.g. "/a b". "*" for `OPTIONS *`.
    std::string path;

    /// The raw query string, without the '?'. Decode it with parse_query().
    std::string query;

    Version version{Version::Http11};
    Headers headers;
    std::string body;

    /// Fields sent after a chunked body (the trailer section). They are
    /// kept apart from `headers`, never merged: a trailer can't change how
    /// the request is routed or framed.
    Headers trailers;

    /// Whether the client wants the connection kept open after this request.
    /// HTTP/1.1 defaults to yes unless "Connection: close" is sent, and
    /// HTTP/1.0 defaults to no unless "Connection: keep-alive" is sent.
    /// HTTP/2 connections always stay open: it has no Connection header.
    [[nodiscard]] bool keep_alive() const noexcept;

    friend bool operator==(const Request&, const Request&) = default;
};

} // namespace http
