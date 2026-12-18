#pragma once

// Ready-made middleware for Router::use().

#include "http/request.hpp"
#include "http/response.hpp"
#include "http/router.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace http {

// The empty `{}` initializers let callers leave those fields out of a
// designated initializer without -Wmissing-designated-field-initializers.
// NOLINTBEGIN(readability-redundant-member-init)
struct CorsOptions {
    /// Origins allowed to read responses, exactly as browsers send them in
    /// the Origin header, e.g. "https://example.com" (scheme, host and any
    /// port; no path or trailing slash). "*" allows every origin.
    std::vector<std::string> allowed_origins{};
    /// Methods a preflight request may ask for. GET, HEAD and POST with
    /// simple headers need no preflight.
    std::vector<Method> allowed_methods{Method::Get, Method::Head, Method::Post};
    /// Request headers a preflight request may ask for, e.g. "Content-Type".
    std::vector<std::string> allowed_headers{};
    /// Response headers, beyond the CORS-safelisted ones, that scripts may
    /// read, e.g. "ETag".
    std::vector<std::string> exposed_headers{};
    /// Whether requests with cookies or HTTP authentication are allowed.
    /// Responses then name the origin rather than "*", as browsers require.
    /// Needs the origins listed: with "*", cors() throws
    /// std::invalid_argument, as any website could read users' data.
    bool allow_credentials = false;
    /// How long a browser may cache a preflight answer.
    std::optional<std::chrono::seconds> max_age = std::chrono::minutes{10};
};

// NOLINTEND(readability-redundant-member-init)

/// Cross-Origin Resource Sharing: lets scripts on the allowed origins read
/// this server's responses.
///
/// - A preflight request (OPTIONS with Origin and
///   Access-Control-Request-Method) from an allowed origin is answered
///   directly with 204 and the allowed methods and headers. It never
///   reaches the routes, so they need no OPTIONS handlers.
/// - Any other request from an allowed origin is handled normally, and the
///   response gets Access-Control-Allow-Origin (and the other headers that
///   apply).
/// - Requests from other origins, and requests without an Origin header,
///   pass through untouched. The browser then withholds the response from
///   the script; CORS restricts what browsers expose, it isn't access
///   control on the server.
///
/// Responses that depend on the Origin header say so with "Vary: Origin",
/// so caches keep one copy per origin.
///
/// Throws std::invalid_argument if an allowed header name isn't a valid
/// token.
[[nodiscard]] Router::MiddlewareFunction cors(CorsOptions options);

// See CorsOptions for why the empty initializers are there.
// NOLINTBEGIN(readability-redundant-member-init)
struct CompressionOptions {
    /// zlib's level, 1 (fastest) to 9 (smallest). 6 is zlib's default and
    /// the usual balance.
    int level = 6;
    /// Bodies smaller than this are sent as they are: gzip's header and
    /// trailer alone are 18 bytes, and tiny bodies hardly compress.
    /// Streamed bodies, whose size isn't known, are always compressed.
    std::size_t min_size = 1024;
    /// Media types worth compressing. An entry ending in '/' matches a
    /// whole type ("text/"), one starting with '+' a structured-syntax
    /// suffix ("+json" matches "application/problem+json"), and any other
    /// entry the exact type. Images, video and archives are already
    /// compressed, so they aren't listed.
    std::vector<std::string> types{"text/",
                                   "application/json",
                                   "application/javascript",
                                   "application/xml",
                                   "application/wasm",
                                   "image/svg+xml",
                                   "+json",
                                   "+xml"};
};

// NOLINTEND(readability-redundant-member-init)

/// Whether the request's Accept-Encoding header allows `coding` (e.g.
/// "gzip"): listed, or covered by "*", with a q-value above 0. Without the
/// header, false: RFC 9110 lets a server assume any coding is acceptable,
/// but clients that don't send it (curl, by default) usually can't decode
/// one.
[[nodiscard]] bool accepts_encoding(const Request& request, std::string_view coding);

/// Compresses response bodies with gzip for clients that accept it.
///
/// A response is compressed when its body is of a type in `types`, is at
/// least `min_size` bytes (or is streamed), and has no Content-Encoding or
/// "Cache-Control: no-transform" already. It then gets "Content-Encoding:
/// gzip", and its ETag, if any, becomes weak: the compressed bytes differ
/// from the original's, so the two mustn't share a strong tag, while weak
/// comparison still lets If-None-Match revalidate. Every response that
/// would be compressed for a client that accepted gzip says "Vary:
/// Accept-Encoding", so caches keep the variants apart.
///
/// A whole body is compressed in one go, and kept as it is if that doesn't
/// make it smaller. A streamed body is compressed piece by piece, each
/// flushed, so the client can still decode each piece as it arrives.
///
/// Add it inside middleware that reads or replaces the body, and outside
/// middleware such as server_timing() that only adds headers. Throws
/// std::invalid_argument if the level isn't 1-9.
[[nodiscard]] Router::MiddlewareFunction compression(CompressionOptions options = {});

/// Adds a Server-Timing header with the time spent inside the rest of the
/// chain, e.g. "Server-Timing: app;dur=0.153" (milliseconds). Browsers show
/// it in their developer tools. Add it first so that it times everything
/// else.
[[nodiscard]] Router::MiddlewareFunction server_timing();

} // namespace http
