// Fuzzes RequestParser with arbitrary bytes and checks that how they arrive
// doesn't matter: parsing the input in one piece and in random chunks must
// give the same requests and the same error. Every request that gets
// through must also be framed unambiguously, and its body must survive
// being re-encoded as chunks and parsed again.
//
// Input: the first byte seeds the chunk sizes; the rest is the byte stream a
// client sends (one or more pipelined requests).

#include "check.hpp"

#include "http/headers.hpp"
#include "http/request.hpp"
#include "http/request_parser.hpp"
#include "http/response.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using http::fuzz::check;

/// What parsing produced, in order: each complete request, then the error
/// that stopped parsing, if any.
using Event = std::variant<http::Request, http::ParseError>;

// Small limits, so the fuzzer reaches every limit check with short inputs.
constexpr http::ParserLimits limits{
    .max_request_line = 256,
    .max_header_bytes = 512,
    .max_header_count = 8,
    .max_body_bytes = 1024,
    .max_chunk_line = 64,
};

/// Parses one complete request from `input`, or returns nullopt.
std::optional<http::Request> parse_one(std::string_view input) {
    http::RequestParser parser{limits};
    if (parser.parse(input).status != http::ParseStatus::Complete) {
        return std::nullopt;
    }
    return parser.take_request();
}

/// Sends `body` back through the parser as a chunked request, in chunks of
/// up to 7 bytes made by encode_chunk(), and checks that it decodes to the
/// same bytes: the server's chunk encoder and the parser's decoder agree.
void check_chunked_round_trip(std::string_view body) {
    std::string request = "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (std::size_t pos = 0; pos < body.size(); pos += 7) {
        request += http::encode_chunk(body.substr(pos, 7));
    }
    request += http::last_chunk;
    const auto decoded = parse_one(request);
    check(decoded.has_value(), "a re-encoded body parses");
    check(decoded && decoded->body == body, "a re-encoded body decodes to the same bytes");
}

void check_request(const http::Request& request) {
    check(!request.target.empty(), "a request has a target");
    check(request.body.size() <= limits.max_body_bytes, "the body is within its limit");
    check(request.headers.size() + request.trailers.size() <= limits.max_header_count,
          "the header and trailer count is within its limit");
    // A chunked body is decoded and its Transfer-Encoding replaced by
    // Content-Length, so no request leaves the parser with both, or with a
    // Transfer-Encoding a handler might misread: the ambiguity behind
    // request smuggling.
    check(!request.headers.contains("Transfer-Encoding"), "no Transfer-Encoding gets through");
    // Repeated Content-Length fields are accepted only if they agree (as RFC
    // 9112 allows), and the body is exactly that long, however it was framed.
    std::size_t content_length = 0;
    for (const http::HeaderField& field : request.headers) {
        if (std::ranges::equal(field.name, std::string_view{"content-length"}, [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == b;
            })) {
            content_length = std::stoul(field.value);
        }
    }
    check(request.body.size() == content_length, "the body is as long as Content-Length says");
    check_chunked_round_trip(request.body);
}

/// Feeds `data` to a parser the way the server does: append what arrived,
/// parse, drop the consumed bytes, and repeat while requests complete.
/// `next_chunk()` says how many bytes arrive at a time.
template <typename NextChunk>
std::vector<Event> parse_stream(std::string_view data, NextChunk next_chunk) {
    http::RequestParser parser{limits};
    std::vector<Event> events;
    std::string buffer;
    std::size_t fed = 0;
    while (fed < data.size()) {
        const std::size_t n = std::min(next_chunk(), data.size() - fed);
        buffer.append(data.substr(fed, n));
        fed += n;
        for (;;) {
            const http::ParseResult result = parser.parse(buffer);
            check(result.consumed <= buffer.size(), "consumed bytes are within the input");
            buffer.erase(0, result.consumed);
            if (result.status == http::ParseStatus::NeedMore) {
                break;
            }
            if (result.status == http::ParseStatus::Error) {
                const auto error = parser.error();
                check(error.has_value(), "an error is reported");
                events.emplace_back(error.value_or(http::ParseError::BadRequest));
                return events;
            }
            http::Request request = parser.take_request();
            check_request(request);
            events.emplace_back(std::move(request));
        }
    }
    return events;
}

} // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span input{data, size};
    if (input.empty()) {
        return 0;
    }
    const std::uint8_t seed = input.front();
    const auto rest = input.subspan(1);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as chars
    const std::string_view stream{reinterpret_cast<const char*>(rest.data()), rest.size()};

    const auto whole = parse_stream(stream, [] { return std::numeric_limits<std::size_t>::max(); });

    // Chunks of 1 to `max_chunk` bytes; a seed of 0 (mod 32) feeds one byte
    // at a time. xorshift: deterministic, so a failure reproduces.
    const std::size_t max_chunk = (std::size_t{seed} % 32) + 1;
    std::uint32_t state = seed + 1U;
    const auto chunked = parse_stream(stream, [&] {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        return (std::size_t{state} % max_chunk) + 1;
    });

    check(whole == chunked, "the same requests and errors whatever the chunking");
    return 0;
}
