#pragma once

#include "http/conditional.hpp"
#include "http/request.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace http {

/// A range of bytes within a representation, both ends inclusive, as in
/// "Range: bytes=0-499" (the first 500 bytes).
struct ByteRange {
    std::uint64_t first = 0;
    std::uint64_t last = 0;

    [[nodiscard]] std::uint64_t length() const noexcept { return last - first + 1; }

    /// The Content-Range value for this range of a representation `size`
    /// bytes long, e.g. "bytes 0-499/1234".
    [[nodiscard]] std::string content_range(std::uint64_t size) const;

    friend bool operator==(const ByteRange&, const ByteRange&) = default;
};

/// Serve the whole representation, as if there were no Range header: there
/// was none, or it is to be ignored.
struct WholeRepresentation {
    friend bool operator==(WholeRepresentation, WholeRepresentation) = default;
};

/// Answer 416 Range Not Satisfiable: no range requested lies within the
/// representation.
struct RangeNotSatisfiable {
    friend bool operator==(RangeNotSatisfiable, RangeNotSatisfiable) = default;
};

/// What to send in answer to a Range header.
using RangeAnswer = std::variant<WholeRepresentation, ByteRange, RangeNotSatisfiable>;

/// Parses a Range header value (RFC 9110, section 14.2) against a
/// representation `size` bytes long.
///
/// - One satisfiable range: that range, with its end trimmed to the size
///   ("bytes=100-" and "bytes=-100", the last 100 bytes, included).
/// - Several satisfiable ranges: WholeRepresentation. Sending them would
///   need a multipart/byteranges body, which isn't supported; RFC 9110 lets a
///   server ignore Range.
/// - Valid ranges, none satisfiable (all starting past the end):
///   RangeNotSatisfiable.
/// - A unit other than bytes, malformed syntax, or an empty representation:
///   WholeRepresentation, as RFC 9110 says an invalid Range is ignored.
[[nodiscard]] RangeAnswer parse_range(std::string_view value, std::uint64_t size);

/// Decides how to answer a request's Range header, for a resource whose
/// current representation is `size` bytes long and has the validators
/// `current`. Call it after evaluate_preconditions() said Proceed.
///
/// Range applies to GET only. If-Range (RFC 9110, section 13.1.5) makes it
/// conditional: the range is served only if the client's copy is current,
/// judged by strong comparison with the ETag, or by an exact match with
/// Last-Modified. Otherwise the whole representation is sent, so a resumed
/// download can never join pieces of two versions of a file.
[[nodiscard]] RangeAnswer evaluate_range(const Request& request, std::uint64_t size,
                                         const Validators& current);

} // namespace http
