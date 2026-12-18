#include "http/request_parser.hpp"

#include "ascii.hpp"
#include "http/url.hpp"

#include <algorithm>
#include <charconv>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

namespace http {

using detail::iequals;
using detail::is_digit;
using detail::is_field_value_char;
using detail::is_target_char;
using detail::is_token;
using detail::trim_ows;
using detail::valid_authority;

namespace {

/// RFC 9112 asks servers to ignore at least one empty line before a request
/// line. A few are tolerated, but not an unbounded stream of them.
constexpr std::size_t max_leading_empty_lines = 4;

/// Parses a Content-Length value: one or more digits, nothing else.
[[nodiscard]] std::optional<std::size_t> parse_content_length(std::string_view value) noexcept {
    if (value.empty() || !std::ranges::all_of(value, is_digit)) {
        return std::nullopt;
    }
    std::size_t length = 0;
    const char* const first = std::to_address(value.begin());
    const char* const last = std::to_address(value.end());
    const auto [end, ec] = std::from_chars(first, last, length);
    if (ec != std::errc{} || end != last) {
        return std::nullopt; // Overflow.
    }
    return length;
}

[[nodiscard]] constexpr std::optional<unsigned> hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return static_cast<unsigned>(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return static_cast<unsigned>(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F') {
        return static_cast<unsigned>(c - 'A' + 10);
    }
    return std::nullopt;
}

/// Removes leading BWS (spaces and tabs).
[[nodiscard]] std::string_view skip_bws(std::string_view s) noexcept {
    s.remove_prefix(std::min(s.find_first_not_of(" \t"), s.size()));
    return s;
}

/// Removes a leading token from `s`; false if there is none.
[[nodiscard]] bool take_token(std::string_view& s) noexcept {
    std::size_t length = 0;
    while (length < s.size() && detail::is_tchar(s[length])) {
        ++length;
    }
    s.remove_prefix(length);
    return length > 0;
}

/// Removes a leading quoted-string from `s`; false if it is malformed.
[[nodiscard]] bool take_quoted_string(std::string_view& s) noexcept {
    // qdtext and the characters a quoted-pair may escape, as RFC 9110 defines
    // them: no control characters other than tab.
    const auto is_text = [](char c) {
        const auto u = static_cast<unsigned char>(c);
        return c == '\t' || (u >= 0x20 && u != 0x7F);
    };
    s.remove_prefix(1); // The opening quote.
    while (!s.empty()) {
        const char c = s.front();
        s.remove_prefix(1);
        if (c == '"') {
            return true;
        }
        if (c == '\\') {
            if (s.empty() || !is_text(s.front())) {
                return false;
            }
            s.remove_prefix(1);
        } else if (!is_text(c)) {
            return false;
        }
    }
    return false; // Unterminated.
}

/// Whether `s` is a well-formed list of chunk extensions (possibly empty):
///
///     chunk-ext     = *( BWS ";" BWS chunk-ext-name [ BWS "=" BWS chunk-ext-val ] )
///     chunk-ext-val = token / quoted-string
///
/// Their meaning is ignored, as RFC 9112 allows, but their syntax is
/// checked: a parser that skips to the end of the line whatever it holds
/// can disagree with a stricter one in front of it about where a chunk ends.
[[nodiscard]] bool valid_chunk_extensions(std::string_view s) noexcept {
    for (;;) {
        s = skip_bws(s);
        if (s.empty()) {
            return true;
        }
        if (s.front() != ';') {
            return false;
        }
        s.remove_prefix(1);
        s = skip_bws(s);
        if (!take_token(s)) {
            return false;
        }
        s = skip_bws(s);
        if (!s.starts_with('=')) {
            continue;
        }
        s.remove_prefix(1);
        s = skip_bws(s);
        if (s.starts_with('"')) {
            if (!take_quoted_string(s)) {
                return false;
            }
        } else if (!take_token(s)) {
            return false;
        }
    }
}

} // namespace

Status status_for(ParseError error) noexcept {
    switch (error) {
    case ParseError::BadRequest:
        return Status::BadRequest;
    case ParseError::PayloadTooLarge:
        return Status::ContentTooLarge;
    case ParseError::UriTooLong:
        return Status::UriTooLong;
    case ParseError::HeaderFieldsTooLarge:
        return Status::RequestHeaderFieldsTooLarge;
    case ParseError::NotImplemented:
        return Status::NotImplemented;
    case ParseError::VersionNotSupported:
        return Status::HttpVersionNotSupported;
    }
    return Status::BadRequest;
}

RequestParser::RequestParser(ParserLimits limits) noexcept
    : limits_{limits} {}

ParseResult RequestParser::parse(std::string_view input) {
    if (state_ == State::Complete) {
        return {.status = ParseStatus::Complete, .consumed = 0};
    }
    if (state_ == State::Error) {
        return {.status = ParseStatus::Error, .consumed = 0};
    }

    std::size_t pos = 0;

    // The request line and headers are processed one complete line at a time.
    while (state_ == State::RequestLine || state_ == State::Headers) {
        const auto newline = input.find('\n', pos);
        if (newline == std::string_view::npos) {
            // A partial line: wait for more input, unless it already exceeds the limit.
            if (const auto error = check_partial_line(input.size() - pos)) {
                return fail(*error, pos);
            }
            return {.status = ParseStatus::NeedMore, .consumed = pos};
        }

        const std::size_t line_bytes = newline - pos + 1;
        std::string_view line = input.substr(pos, newline - pos);
        pos = newline + 1;

        // Lines should end in CRLF. A bare LF is accepted too, as RFC 9112 allows.
        if (line.ends_with('\r')) {
            line.remove_suffix(1);
        }

        const auto error = state_ == State::RequestLine ? on_request_line(line, line_bytes)
                                                        : on_header_line(line, line_bytes);
        if (error) {
            return fail(*error, pos);
        }
    }

    if (state_ == State::Body) {
        pos += consume_body(input.substr(pos));
    }
    if (chunked_) {
        const auto chunked = parse_chunked(input, pos);
        if (const ParseError* error = std::get_if<ParseError>(&chunked)) {
            return fail(*error, pos);
        }
        pos += std::get<std::size_t>(chunked);
    }
    if (state_ == State::Complete) {
        continue_due_ = false; // The body came with the headers.
    }

    return {.status = state_ == State::Complete ? ParseStatus::Complete : ParseStatus::NeedMore,
            .consumed = pos};
}

Request RequestParser::take_request() {
    Request request = std::move(request_);
    reset();
    return request;
}

void RequestParser::reset() {
    state_ = State::RequestLine;
    error_.reset();
    request_ = Request{};
    leading_empty_lines_ = 0;
    header_bytes_ = 0;
    body_remaining_ = 0;
    chunked_ = false;
    continue_due_ = false;
    target_authority_.reset();
}

ParseResult RequestParser::fail(ParseError error, std::size_t consumed) noexcept {
    state_ = State::Error;
    error_ = error;
    return {.status = ParseStatus::Error, .consumed = consumed};
}

std::optional<ParseError> RequestParser::check_partial_line(std::size_t pending) const noexcept {
    if (state_ == State::RequestLine && pending > limits_.max_request_line) {
        return ParseError::UriTooLong;
    }
    if (state_ == State::Headers && header_bytes_ + pending > limits_.max_header_bytes) {
        return ParseError::HeaderFieldsTooLarge;
    }
    return std::nullopt;
}

std::optional<ParseError> RequestParser::on_request_line(std::string_view line,
                                                         std::size_t line_bytes) {
    if (line_bytes > limits_.max_request_line) {
        return ParseError::UriTooLong;
    }
    if (line.empty()) {
        if (++leading_empty_lines_ > max_leading_empty_lines) {
            return ParseError::BadRequest;
        }
        return std::nullopt;
    }
    if (const auto error = parse_request_line(line)) {
        return error;
    }
    state_ = State::Headers;
    return std::nullopt;
}

std::optional<ParseError> RequestParser::on_header_line(std::string_view line,
                                                        std::size_t line_bytes) {
    header_bytes_ += line_bytes;
    if (header_bytes_ > limits_.max_header_bytes) {
        return ParseError::HeaderFieldsTooLarge;
    }
    if (!line.empty()) {
        return parse_header_line(line);
    }
    // The empty line ends the header section.
    if (const auto error = finish_headers()) {
        return error;
    }
    if (chunked_) {
        state_ = State::ChunkSize;
    } else {
        state_ = body_remaining_ > 0 ? State::Body : State::Complete;
    }
    // An HTTP/1.0 client can't expect 100 Continue (RFC 9110, 10.1.1).
    const auto expect = request_.headers.get("Expect");
    continue_due_ =
        request_.version == Version::Http11 && expect && iequals(*expect, "100-continue");
    return std::nullopt;
}

std::size_t RequestParser::consume_body(std::string_view available) {
    const std::size_t take = std::min(body_remaining_, available.size());
    request_.body.append(available.substr(0, take));
    body_remaining_ -= take;
    if (body_remaining_ == 0) {
        state_ = State::Complete;
    }
    return take;
}

// chunked-body = *chunk last-chunk trailer-section CRLF
// chunk        = chunk-size [ chunk-ext ] CRLF chunk-data CRLF
// last-chunk   = 1*("0") [ chunk-ext ] CRLF
//
// Unlike the request line and headers, every line here must end in CRLF:
// accepting a bare LF (or a lone CR) inside chunked framing is exactly the
// kind of leniency that lets two parsers disagree about where a request ends.
std::variant<std::size_t, ParseError> RequestParser::parse_chunked(std::string_view input,
                                                                   std::size_t pos) {
    const std::size_t start = pos;
    for (;;) {
        StepResult result = Step::NeedMore;
        switch (state_) {
        case State::ChunkSize:
        case State::Trailers:
            result = chunk_line_step(input, pos);
            break;
        case State::ChunkData:
            result = chunk_data_step(input, pos);
            break;
        case State::ChunkDataEnd:
            result = chunk_data_end_step(input, pos);
            break;
        default: // Complete.
            return pos - start;
        }
        if (const ParseError* error = std::get_if<ParseError>(&result)) {
            return *error;
        }
        if (std::get<Step>(result) == Step::NeedMore) {
            return pos - start;
        }
    }
}

// A chunk-size line or a trailer line, which must end in CRLF.
RequestParser::StepResult RequestParser::chunk_line_step(std::string_view input, std::size_t& pos) {
    const auto newline = input.find('\n', pos);
    if (newline == std::string_view::npos) {
        const std::size_t pending = input.size() - pos;
        if (state_ == State::ChunkSize && pending > limits_.max_chunk_line) {
            return ParseError::BadRequest;
        }
        if (state_ == State::Trailers && header_bytes_ + pending > limits_.max_header_bytes) {
            return ParseError::HeaderFieldsTooLarge;
        }
        return Step::NeedMore;
    }
    const std::size_t line_bytes = newline - pos + 1;
    std::string_view line = input.substr(pos, newline - pos);
    pos = newline + 1;
    // Size limits first, as for a partial line above: otherwise a line that
    // is too long and malformed would get a different error depending on
    // whether its end had arrived yet (found by fuzzing).
    if (state_ == State::ChunkSize && line_bytes > limits_.max_chunk_line) {
        return ParseError::BadRequest;
    }
    if (state_ == State::Trailers && header_bytes_ + line_bytes > limits_.max_header_bytes) {
        return ParseError::HeaderFieldsTooLarge;
    }
    if (!line.ends_with('\r')) {
        return ParseError::BadRequest;
    }
    line.remove_suffix(1);

    const std::optional<ParseError> error =
        state_ == State::Trailers ? on_trailer_line(line, line_bytes) : on_chunk_size_line(line);
    if (error) {
        return *error;
    }
    return Step::Continue;
}

RequestParser::Step RequestParser::chunk_data_step(std::string_view input, std::size_t& pos) {
    const std::size_t take = std::min(body_remaining_, input.size() - pos);
    request_.body.append(input.substr(pos, take));
    pos += take;
    body_remaining_ -= take;
    if (body_remaining_ > 0) {
        return Step::NeedMore;
    }
    state_ = State::ChunkDataEnd;
    return Step::Continue;
}

// The CRLF after a chunk's data: exactly those two bytes.
RequestParser::StepResult RequestParser::chunk_data_end_step(std::string_view input,
                                                             std::size_t& pos) {
    const std::string_view end = input.substr(pos, 2);
    if (!std::string_view{"\r\n"}.starts_with(end)) {
        return ParseError::BadRequest;
    }
    if (end.size() < 2) {
        return Step::NeedMore;
    }
    pos += 2;
    state_ = State::ChunkSize;
    return Step::Continue;
}

// chunk-size [ chunk-ext ], with the CRLF already removed.
std::optional<ParseError> RequestParser::on_chunk_size_line(std::string_view line) {
    constexpr std::size_t max_before_shift = (std::numeric_limits<std::size_t>::max() - 15) / 16;
    std::size_t size = 0;
    std::size_t digits = 0;
    for (const char c : line) {
        const auto value = hex_value(c);
        if (!value) {
            break;
        }
        // Stop as soon as the size is out of reach: no overflow, however
        // many digits are sent.
        if (size > max_before_shift || (size * 16) + *value > limits_.max_body_bytes) {
            return ParseError::PayloadTooLarge;
        }
        size = (size * 16) + *value;
        ++digits;
    }
    if (digits == 0 || !valid_chunk_extensions(line.substr(digits))) {
        return ParseError::BadRequest;
    }
    if (size > limits_.max_body_bytes - request_.body.size()) {
        return ParseError::PayloadTooLarge;
    }

    if (size == 0) {
        state_ = State::Trailers;
    } else {
        body_remaining_ = size;
        state_ = State::ChunkData;
    }
    return std::nullopt;
}

std::optional<ParseError> RequestParser::on_trailer_line(std::string_view line,
                                                         std::size_t line_bytes) {
    // Trailers share the header section's limits.
    header_bytes_ += line_bytes;
    if (header_bytes_ > limits_.max_header_bytes) {
        return ParseError::HeaderFieldsTooLarge;
    }
    if (!line.empty()) {
        return parse_field_line(line, request_.trailers);
    }
    finish_chunked();
    state_ = State::Complete;
    return std::nullopt;
}

// The decoding RFC 9112 (section 7.1.3) describes: the body is now known,
// so it is framed by Content-Length, as if it had been sent that way.
void RequestParser::finish_chunked() {
    request_.headers.remove("Transfer-Encoding");
    request_.headers.set("Content-Length", std::to_string(request_.body.size()));
}

// request-line = method SP request-target SP HTTP-version
std::optional<ParseError> RequestParser::parse_request_line(std::string_view line) {
    const auto first_space = line.find(' ');
    const auto last_space = line.rfind(' ');
    if (first_space == std::string_view::npos || first_space == last_space) {
        return ParseError::BadRequest;
    }

    const std::string_view method = line.substr(0, first_space);
    const std::string_view target = line.substr(first_space + 1, last_space - first_space - 1);
    const std::string_view version = line.substr(last_space + 1);

    // Syntax errors (400) are reported before unsupported features (505, 501).
    if (!is_token(method) || target.empty() || !std::ranges::all_of(target, is_target_char)) {
        return ParseError::BadRequest;
    }
    if (version.size() != 8 || !version.starts_with("HTTP/") || !is_digit(version[5]) ||
        version[6] != '.' || !is_digit(version[7])) {
        return ParseError::BadRequest;
    }

    if (version == "HTTP/1.1") {
        request_.version = Version::Http11;
    } else if (version == "HTTP/1.0") {
        request_.version = Version::Http10;
    } else {
        return ParseError::VersionNotSupported;
    }

    const auto parsed_method = parse_method(method);
    if (!parsed_method) {
        return ParseError::NotImplemented;
    }
    request_.method = *parsed_method;

    return parse_target(target);
}

// Accepts the three request-target forms a server sees:
//   origin-form    /path?query
//   absolute-form  http://host/path?query   (sent to proxies; servers must accept it)
//   asterisk-form  *                        (only with OPTIONS)
std::optional<ParseError> RequestParser::parse_target(std::string_view target) {
    request_.target = std::string{target};

    if (target == "*") {
        if (request_.method != Method::Options) {
            return ParseError::BadRequest;
        }
        request_.path = "*";
        return std::nullopt;
    }

    std::string_view path_and_query = target;
    bool absolute_form = false;
    for (const std::string_view scheme : {"http://", "https://"}) {
        if (target.size() > scheme.size() && iequals(target.substr(0, scheme.size()), scheme)) {
            const std::string_view rest = target.substr(scheme.size());
            const auto authority_end = rest.find_first_of("/?");
            const std::string_view authority = rest.substr(0, authority_end);
            if (!valid_authority(authority)) {
                return ParseError::BadRequest;
            }
            target_authority_ = std::string{authority};
            path_and_query = authority_end == std::string_view::npos ? std::string_view{}
                                                                     : rest.substr(authority_end);
            absolute_form = true;
            break;
        }
    }

    const auto question = path_and_query.find('?');
    std::string_view raw_path = path_and_query.substr(0, question);
    if (question != std::string_view::npos) {
        request_.query = std::string{path_and_query.substr(question + 1)};
    }
    if (absolute_form && raw_path.empty()) {
        raw_path = "/"; // "http://host" and "http://host?q" mean path "/".
    }
    if (!raw_path.starts_with('/')) {
        return ParseError::BadRequest;
    }

    auto decoded = percent_decode(raw_path, UrlComponent::Path);
    // A decoded NUL could truncate the path when it reaches a C API (e.g. open()).
    if (!decoded || decoded->find('\0') != std::string::npos) {
        return ParseError::BadRequest;
    }
    request_.path = std::move(*decoded);
    return std::nullopt;
}

std::optional<ParseError> RequestParser::parse_header_line(std::string_view line) {
    return parse_field_line(line, request_.headers);
}

// field-line = field-name ":" OWS field-value OWS
std::optional<ParseError> RequestParser::parse_field_line(std::string_view line, Headers& fields) {
    // A line starting with whitespace is an obs-fold continuation: RFC 9112
    // lets a server reject it.
    if (line.front() == ' ' || line.front() == '\t') {
        return ParseError::BadRequest;
    }

    const auto colon = line.find(':');
    if (colon == std::string_view::npos) {
        return ParseError::BadRequest;
    }

    // is_token also rejects whitespace between the name and the colon, which
    // RFC 9112 requires servers to reject.
    const std::string_view name = line.substr(0, colon);
    const std::string_view value = trim_ows(line.substr(colon + 1));
    if (!is_token(name) || !std::ranges::all_of(value, is_field_value_char)) {
        return ParseError::BadRequest;
    }

    // Headers and trailers together share the limit.
    if (request_.headers.size() + request_.trailers.size() >= limits_.max_header_count) {
        return ParseError::HeaderFieldsTooLarge;
    }
    fields.add(std::string{name}, std::string{value});
    return std::nullopt;
}

// Checks the header section as a whole and works out how the body is framed.
std::optional<ParseError> RequestParser::finish_headers() {
    const std::size_t host_count = request_.headers.count("Host");
    if (host_count > 1 || (request_.version == Version::Http11 && host_count == 0)) {
        return ParseError::BadRequest;
    }
    // With an absolute-form target, the target names the host, and Host is
    // ignored (RFC 9112, section 3.2.2). Replacing it means routes and
    // middleware see the host the request was for, whichever they read.
    if (target_authority_) {
        request_.headers.set("Host", std::move(*target_authority_));
        target_authority_.reset();
    }

    if (request_.headers.contains("Transfer-Encoding")) {
        return check_transfer_encoding();
    }

    // Repeated Content-Length fields are allowed only if they all agree.
    std::optional<std::size_t> content_length;
    for (const HeaderField& field : request_.headers) {
        if (!iequals(field.name, "Content-Length")) {
            continue;
        }
        const auto length = parse_content_length(field.value);
        if (!length || (content_length && *content_length != *length)) {
            return ParseError::BadRequest;
        }
        content_length = length;
    }

    if (content_length.value_or(0) > limits_.max_body_bytes) {
        return ParseError::PayloadTooLarge;
    }
    // The body isn't reserved up front: that would let a client make the
    // server allocate max_body_bytes just by sending the header.
    body_remaining_ = content_length.value_or(0);
    return std::nullopt;
}

// Decides whether a request with Transfer-Encoding can be read. RFC 9112
// (section 6) leaves servers some choices; each is made the strict way.
std::optional<ParseError> RequestParser::check_transfer_encoding() {
    // Both framing headers is the classic request-smuggling vector. RFC 9112
    // lets a server either reject the request or let Transfer-Encoding win;
    // rejecting leaves nothing for two parsers to disagree on.
    if (request_.headers.contains("Content-Length")) {
        return ParseError::BadRequest;
    }
    // HTTP/1.0 has no transfer codings, so the framing can't be trusted.
    if (request_.version == Version::Http10) {
        return ParseError::BadRequest;
    }

    std::size_t codings = 0;
    bool chunked_seen = false;
    bool chunked_last = false;
    for (const HeaderField& field : request_.headers) {
        if (!iequals(field.name, "Transfer-Encoding")) {
            continue;
        }
        std::string_view rest = field.value;
        while (!rest.empty()) {
            const auto [item, tail] = detail::split_once(rest, ',');
            rest = tail;
            const std::string_view coding = trim_ows(item);
            if (coding.empty()) {
                continue; // Empty list elements are allowed.
            }
            ++codings;
            chunked_last = iequals(coding, "chunked");
            if (chunked_last && std::exchange(chunked_seen, true)) {
                return ParseError::BadRequest; // Chunked twice.
            }
        }
    }
    // Without chunked as the final coding, the body's length can't be
    // determined: RFC 9112 requires 400.
    if (!chunked_last) {
        return ParseError::BadRequest;
    }
    // Chunked on top of another coding (e.g. "gzip, chunked"): readable, but
    // the body would still be encoded, and decoding it isn't implemented.
    if (codings > 1) {
        return ParseError::NotImplemented;
    }
    chunked_ = true;
    return std::nullopt;
}

} // namespace http
