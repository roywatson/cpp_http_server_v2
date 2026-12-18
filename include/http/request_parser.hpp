#pragma once

#include "http/request.hpp"
#include "http/status.hpp"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace http {

/// Size limits that protect the server from oversized or hostile requests.
struct ParserLimits {
    /// Longest request line, e.g. "GET /path HTTP/1.1", including its line ending.
    std::size_t max_request_line = std::size_t{8} * 1024;
    /// Total size of all header lines, including line endings.
    std::size_t max_header_bytes = std::size_t{16} * 1024;
    std::size_t max_header_count = 100;
    /// Largest body, after decoding a chunked one.
    std::size_t max_body_bytes = std::size_t{1024} * 1024;
    /// Longest chunk-size line of a chunked body, including chunk
    /// extensions and the line ending.
    std::size_t max_chunk_line = 1024;
};

/// Why a request was rejected. Each value maps to an HTTP status code.
enum class ParseError {
    BadRequest,           ///< 400: malformed syntax.
    UriTooLong,           ///< 414: request line exceeds max_request_line.
    HeaderFieldsTooLarge, ///< 431: header section exceeds its limits.
    PayloadTooLarge,      ///< 413: the body exceeds max_body_bytes.
    NotImplemented,       ///< 501: unknown method, or a transfer coding other than chunked.
    VersionNotSupported,  ///< 505: a well-formed version other than 1.0 or 1.1.
};

/// The response status that reports `error` to the client.
[[nodiscard]] Status status_for(ParseError error) noexcept;

enum class ParseStatus {
    NeedMore, ///< The request isn't complete yet. Feed in more bytes.
    Complete, ///< A full request is ready. Get it with take_request().
    Error,    ///< The request is invalid. See error().
};

struct ParseResult {
    ParseStatus status;
    /// How many bytes at the start of the input were consumed. The caller
    /// must drop them from its buffer before the next call.
    std::size_t consumed;
};

/// An incremental parser for HTTP/1.1 requests.
///
/// The caller owns the receive buffer. Append incoming bytes to it, call
/// parse() with the whole buffer, then erase the `consumed` bytes from the
/// front. A partial line is left unconsumed until the rest of it arrives, so
/// requests may be split across reads at any byte. Bytes after a complete
/// request (pipelining) are not consumed and remain for the next request.
///
/// The parser never reads past the input it is given and enforces all
/// ParserLimits as it goes, including on partial lines, so a client can't
/// make it buffer without bound.
///
/// Bodies are framed by Content-Length or by chunked transfer coding (RFC
/// 9112, section 7.1). A chunked body is decoded as it arrives; once it is
/// complete, Transfer-Encoding is replaced by the Content-Length of the
/// decoded body, so handlers see one kind of request either way. Trailer
/// fields go to Request::trailers. The chunked framing is parsed strictly
/// (lines must end in CRLF, chunk extensions must be well-formed), because
/// lenient chunk parsing is a known source of request smuggling.
///
/// Rejected: both Content-Length and Transfer-Encoding (400), chunked not
/// being the final coding (400), Transfer-Encoding in HTTP/1.0 (400), other
/// transfer codings such as gzip (501), obs-fold header continuation lines
/// (400), and the authority form of the request-target used by CONNECT.
class RequestParser {
public:
    explicit RequestParser(ParserLimits limits = {}) noexcept;

    /// Parses as much of `input` as possible. After Complete or Error, further
    /// calls return the same status and consume nothing until reset().
    [[nodiscard]] ParseResult parse(std::string_view input);

    /// The error that stopped parsing, if parse() returned Error.
    [[nodiscard]] std::optional<ParseError> error() const noexcept { return error_; }

    /// Moves out the completed request and resets the parser for the next one.
    /// Call only after parse() returned Complete.
    [[nodiscard]] Request take_request();

    /// Discards all state, ready for a new request.
    void reset();

    /// Whether to send "100 Continue" now: true once per request, after
    /// parse() returned NeedMore for an HTTP/1.1 request with
    /// "Expect: 100-continue" whose headers are complete and whose body is
    /// still to come. Such a client waits for it (or for about a second)
    /// before sending the body. Clears the flag.
    [[nodiscard]] bool take_continue() noexcept { return std::exchange(continue_due_, false); }

private:
    enum class State {
        RequestLine,
        Headers,
        Body,         ///< A Content-Length body.
        ChunkSize,    ///< A chunk-size line, or the last chunk's.
        ChunkData,    ///< The data of a chunk.
        ChunkDataEnd, ///< The CRLF after a chunk's data.
        Trailers,     ///< Trailer fields, up to the empty line.
        Complete,
        Error,
    };

    [[nodiscard]] ParseResult fail(ParseError error, std::size_t consumed) noexcept;

    // Per-state steps of parse().
    [[nodiscard]] std::optional<ParseError> check_partial_line(std::size_t pending) const noexcept;
    [[nodiscard]] std::optional<ParseError> on_request_line(std::string_view line,
                                                            std::size_t line_bytes);
    [[nodiscard]] std::optional<ParseError> on_header_line(std::string_view line,
                                                           std::size_t line_bytes);
    [[nodiscard]] std::size_t consume_body(std::string_view available);
    [[nodiscard]] std::optional<ParseError> on_chunk_size_line(std::string_view line);
    [[nodiscard]] std::optional<ParseError> on_trailer_line(std::string_view line,
                                                            std::size_t line_bytes);
    /// Whether a step of the chunked-body states can go on, or needs more input.
    enum class Step { Continue, NeedMore };
    using StepResult = std::variant<Step, ParseError>;
    [[nodiscard]] StepResult chunk_line_step(std::string_view input, std::size_t& pos);
    [[nodiscard]] Step chunk_data_step(std::string_view input, std::size_t& pos);
    [[nodiscard]] StepResult chunk_data_end_step(std::string_view input, std::size_t& pos);
    /// Runs the chunked-body states; returns how much of `input` from `pos` was consumed.
    [[nodiscard]] std::variant<std::size_t, ParseError> parse_chunked(std::string_view input,
                                                                      std::size_t pos);
    void finish_chunked();

    // Grammar for the individual pieces.
    [[nodiscard]] std::optional<ParseError> parse_request_line(std::string_view line);
    [[nodiscard]] std::optional<ParseError> parse_target(std::string_view target);
    [[nodiscard]] std::optional<ParseError> parse_header_line(std::string_view line);
    [[nodiscard]] std::optional<ParseError> parse_field_line(std::string_view line,
                                                             Headers& fields);
    [[nodiscard]] std::optional<ParseError> finish_headers();
    [[nodiscard]] std::optional<ParseError> check_transfer_encoding();

    ParserLimits limits_;
    State state_{State::RequestLine};
    std::optional<ParseError> error_;
    Request request_;
    std::size_t leading_empty_lines_{0};
    std::size_t header_bytes_{0};
    std::size_t body_remaining_{0};
    bool chunked_{false};
    bool continue_due_{false};
    /// The host of an absolute-form target, which replaces Host once the
    /// header section is complete.
    std::optional<std::string> target_authority_;
};

} // namespace http
