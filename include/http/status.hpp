#pragma once

#include <string_view>

namespace http {

/// HTTP response status codes used by the server. The enumerator's value is
/// the numeric code, so `static_cast<Status>(418)` also works for codes not
/// listed here.
enum class Status {
    Ok = 200,
    Created = 201,
    Accepted = 202,
    NoContent = 204,
    PartialContent = 206,

    MovedPermanently = 301,
    Found = 302,
    SeeOther = 303,
    NotModified = 304,
    TemporaryRedirect = 307,
    PermanentRedirect = 308,

    BadRequest = 400,
    Unauthorized = 401,
    Forbidden = 403,
    NotFound = 404,
    MethodNotAllowed = 405,
    RequestTimeout = 408,
    Conflict = 409,
    PreconditionFailed = 412,
    ContentTooLarge = 413,
    UriTooLong = 414,
    UnsupportedMediaType = 415,
    RangeNotSatisfiable = 416,
    RequestHeaderFieldsTooLarge = 431,

    InternalServerError = 500,
    NotImplemented = 501,
    ServiceUnavailable = 503,
    HttpVersionNotSupported = 505,
};

/// The numeric status code, e.g. 404.
[[nodiscard]] constexpr int code(Status status) noexcept {
    return static_cast<int>(status);
}

/// The standard reason phrase from RFC 9110, e.g. "Not Found". Empty for
/// codes not listed in Status.
[[nodiscard]] std::string_view reason_phrase(Status status) noexcept;

/// Whether a response with this status may carry a body. RFC 9110 forbids
/// one for 1xx, 204 and 304.
[[nodiscard]] constexpr bool allows_body(Status status) noexcept {
    const int c = code(status);
    return c >= 200 && c != 204 && c != 304;
}

} // namespace http
