#pragma once

// HTTP/2 for tests: frames built and parsed by hand, and a minimal blocking
// client. Uses the library's HPACK, which hpack_test checks against RFC
// 7541's examples.

#include "http/hpack.hpp"
#include "http/http2.hpp"
#include "support/http_client.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace http::test::h2 {

// Flags, unsigned so they combine without promotion to int.
inline constexpr unsigned end_stream = 0x1;
inline constexpr unsigned ack = 0x1;
inline constexpr unsigned end_headers = 0x4;
inline constexpr unsigned padded = 0x8;
inline constexpr unsigned priority = 0x20;

struct Frame {
    http2::FrameType type;
    std::uint8_t flags;
    std::uint32_t stream;
    std::string payload;
};

/// A frame's bytes.
[[nodiscard]] std::string frame(http2::FrameType type, unsigned flags, std::uint32_t stream,
                                std::string_view payload = {});

/// A SETTINGS frame with these {identifier, value} pairs.
[[nodiscard]] std::string
settings(const std::vector<std::pair<std::uint16_t, std::uint32_t>>& values = {});

/// A 32-bit big-endian value's bytes, and back.
[[nodiscard]] std::string u32(std::uint32_t value);
[[nodiscard]] std::uint32_t get32(std::string_view bytes, std::size_t at = 0);

/// Removes the complete frames from the front of `buffer` and returns them.
[[nodiscard]] std::vector<Frame> take_frames(std::string& buffer);

/// A request's header fields: the four pseudo-headers, then `extra`.
[[nodiscard]] std::vector<HeaderField> request_fields(std::string method, std::string path,
                                                      std::vector<HeaderField> extra = {});

/// A response as the client sees it on one stream.
struct StreamResponse {
    std::vector<HeaderField> fields;
    std::string body;
    bool ended = false;
    std::optional<http2::ErrorCode> reset;

    [[nodiscard]] std::optional<std::string> get(std::string_view name) const;
    /// The :status, or "none".
    [[nodiscard]] std::string status() const;
};

/// Follows the frames a server sends: decodes header blocks, collects
/// bodies, and notes resets and GOAWAYs.
class Tracker {
public:
    void track(const Frame& frame);

    [[nodiscard]] StreamResponse& response(std::uint32_t stream) { return responses_[stream]; }

    [[nodiscard]] const std::vector<Frame>& goaways() const noexcept { return goaways_; }

    /// The error code of the last GOAWAY, if any.
    [[nodiscard]] std::optional<http2::ErrorCode> goaway_code() const;

private:
    hpack::Decoder decoder_;
    std::string header_block_;
    std::map<std::uint32_t, StreamResponse> responses_;
    std::vector<Frame> goaways_;
};

/// A blocking HTTP/2 client on a connection the caller made: plain or TLS,
/// through `read` and `write`. Reads time out with the connection's own
/// receive timeout.
class Client {
public:
    using Writer = std::function<void(std::string_view)>;

    Client(ByteReader read, Writer write);

    /// Sends the preface and `client_settings`.
    void start(const std::string& client_settings = settings());

    void send(std::string_view bytes) { write_(bytes); }

    /// A header block for `fields`, from this client's encoder.
    [[nodiscard]] std::string block(const std::vector<HeaderField>& fields);

    /// Sends a request; `body`, if any, in one DATA frame.
    void send_request(std::uint32_t stream, const std::vector<HeaderField>& fields,
                      std::optional<std::string> body = std::nullopt);

    /// Reads until `stream`'s response has ended or been reset. Throws
    /// std::runtime_error if the connection closes or times out first.
    const StreamResponse& await(std::uint32_t stream);

    /// Reads until a GOAWAY arrives or the connection closes; returns its
    /// error code, if one arrived.
    std::optional<http2::ErrorCode> await_goaway();

    /// Whether the server has closed the connection, reading (and
    /// tracking) whatever it sent first.
    [[nodiscard]] bool closed();

    [[nodiscard]] Tracker& tracker() noexcept { return tracker_; }

private:
    /// Reads once and tracks the frames that completed; false at the end
    /// of the stream.
    bool read_more();

    ByteReader read_;
    Writer write_;
    hpack::Encoder encoder_;
    Tracker tracker_;
    std::string buffer_;
};

} // namespace http::test::h2
