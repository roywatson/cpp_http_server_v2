#include "http/http2.hpp"

#include "ascii.hpp"
#include "connection.hpp" // log_access, report_error
#include "current_date.hpp"
#include "http/status.hpp"
#include "http/url.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <exception>
#include <format>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace http::http2 {

using detail::is_field_value_char;
using detail::is_tchar;

namespace {

constexpr std::uint8_t flag_end_stream = 0x1;
constexpr std::uint8_t flag_ack = 0x1;
constexpr std::uint8_t flag_end_headers = 0x4;
constexpr std::uint8_t flag_padded = 0x8;
constexpr std::uint8_t flag_priority = 0x20;

constexpr std::size_t frame_header_size = 9;
constexpr std::int64_t max_window = 0x7FFF'FFFF;
/// The window every stream starts with, before SETTINGS change it.
constexpr std::int64_t default_window = 65535;
/// How many streams this side reset are remembered, to ignore what the
/// client sent before it saw the reset.
constexpr std::size_t remembered_resets = 256;
/// Client resets tolerated before the ratio below is checked.
constexpr std::size_t reset_allowance = 100;

enum class Setting : std::uint16_t {
    HeaderTableSize = 0x1,
    EnablePush = 0x2,
    MaxConcurrentStreams = 0x3,
    InitialWindowSize = 0x4,
    MaxFrameSize = 0x5,
    MaxHeaderListSize = 0x6,
};

[[nodiscard]] std::uint32_t read32(std::string_view bytes, std::size_t at = 0) noexcept {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value = (value << 8U) | static_cast<unsigned char>(bytes[at + i]);
    }
    return value;
}

[[nodiscard]] std::uint16_t read16(std::string_view bytes, std::size_t at) noexcept {
    return static_cast<std::uint16_t>((unsigned{static_cast<unsigned char>(bytes[at])} << 8U) |
                                      unsigned{static_cast<unsigned char>(bytes[at + 1])});
}

void put_bytes(std::string& out, std::uint64_t value, unsigned count) {
    for (unsigned i = count; i-- > 0;) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    }
}

/// Fields that only make sense on one HTTP/1.1 connection, and so are
/// malformed in an HTTP/2 request (RFC 9113, section 8.2.2) and dropped
/// from responses.
[[nodiscard]] bool is_connection_specific(std::string_view name) noexcept {
    constexpr std::array names{
        std::string_view{"connection"},       std::string_view{"keep-alive"},
        std::string_view{"proxy-connection"}, std::string_view{"transfer-encoding"},
        std::string_view{"upgrade"},
    };
    return std::ranges::any_of(names,
                               [name](std::string_view n) { return detail::iequals(n, name); });
}

/// A field name as HTTP/2 requires it: a token, in lowercase.
[[nodiscard]] bool is_valid_name(std::string_view name) noexcept {
    return !name.empty() &&
           std::ranges::all_of(name, [](char c) { return is_tchar(c) && (c < 'A' || c > 'Z'); });
}

/// A field value as RFC 9113 (section 8.2.1) requires it: no NUL, CR or
/// LF, and no whitespace at either end.
[[nodiscard]] bool is_valid_value(std::string_view value) noexcept {
    if (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.back() == ' ' ||
                           value.back() == '\t')) {
        return false;
    }
    return std::ranges::all_of(value, is_field_value_char);
}

/// A URI scheme (RFC 3986, section 3.1): ALPHA *( ALPHA / DIGIT / "+" /
/// "-" / "." ).
[[nodiscard]] bool is_valid_scheme(std::string_view scheme) noexcept {
    return !scheme.empty() && detail::is_alpha(scheme.front()) &&
           std::ranges::all_of(scheme, [](char c) {
               return detail::is_alpha(c) || detail::is_digit(c) || c == '+' || c == '-' ||
                      c == '.';
           });
}

/// Whether the pseudo-header values could have come from an HTTP/1.1
/// request line: HPACK carries any bytes, and these reach handlers and the
/// access log, which an HTTP/1.1 parser would have protected. A method is
/// a token, a path visible ASCII, and an authority a host[:port].
[[nodiscard]] bool request_line_ok(std::string_view method, std::string_view scheme,
                                   std::string_view path,
                                   const std::optional<std::string>& authority) noexcept {
    return detail::is_token(method) && is_valid_scheme(scheme) && !path.empty() &&
           std::ranges::all_of(path, detail::is_target_char) &&
           (!authority || detail::valid_authority(*authority));
}

[[nodiscard]] std::string to_lower(std::string_view text) {
    std::string out{text};
    std::ranges::transform(out, out.begin(), detail::to_lower);
    return out;
}

[[nodiscard]] std::optional<std::uint64_t> parse_length(std::string_view text) noexcept {
    if (text.empty() || !std::ranges::all_of(text, detail::is_digit)) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const char* const first = std::to_address(text.begin());
    const char* const last = std::to_address(text.end());
    const auto [end, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || end != last) {
        return std::nullopt; // Overflow.
    }
    return value;
}

/// The response's header fields for HTTP/2: :status first, names in
/// lowercase, without the HTTP/1.1 connection fields, and with
/// content-length and date as serialize_head() would add them. Throws
/// std::invalid_argument for a field serialize_head() would refuse.
[[nodiscard]] std::vector<HeaderField> response_fields(const Response& response) {
    std::vector<HeaderField> fields;
    fields.reserve(response.headers.size() + 3);
    fields.push_back({.name = ":status", .value = std::to_string(code(response.status))});
    bool has_date = false;
    for (const HeaderField& field : response.headers) {
        if (!detail::is_token(field.name)) {
            throw std::invalid_argument(std::format("invalid header name: \"{}\"", field.name));
        }
        if (!std::ranges::all_of(field.value, is_field_value_char)) {
            throw std::invalid_argument(
                std::format("invalid character in value of header \"{}\"", field.name));
        }
        std::string name = to_lower(field.name);
        if (name == "content-length" || is_connection_specific(name)) {
            continue; // The length is decided below; HTTP/2 has no connection fields.
        }
        has_date = has_date || name == "date";
        // HTTP/1.1 ignores whitespace around a value; HTTP/2 forbids it.
        fields.push_back(
            {.name = std::move(name), .value = std::string{detail::trim_ows(field.value)}});
    }
    if (!has_date) {
        fields.push_back({.name = "date", .value = std::string{detail::current_http_date()}});
    }
    if (allows_body(response.status)) {
        if (!response.stream) {
            fields.push_back(
                {.name = "content-length", .value = std::to_string(response.body.size())});
        } else if (response.stream_size) {
            fields.push_back(
                {.name = "content-length", .value = std::to_string(*response.stream_size)});
        }
    }
    return fields;
}

/// The next non-empty piece of `response`'s streamed body, or nullopt at
/// its end. With a declared size, `remaining` counts it down, and a body
/// longer or shorter than declared throws std::length_error, as for
/// HTTP/1.1. Whatever the producer throws propagates.
std::optional<std::string> next_body_piece(const Response& response, std::uint64_t& remaining) {
    for (;;) {
        std::optional<std::string> piece = response.stream();
        if (!piece) {
            if (response.stream_size && remaining != 0) {
                throw std::length_error(
                    std::format("body stream produced {} bytes fewer than the {} declared",
                                remaining, *response.stream_size));
            }
            return std::nullopt;
        }
        if (piece->empty()) {
            continue;
        }
        if (response.stream_size) {
            if (piece->size() > remaining) {
                throw std::length_error(std::format(
                    "body stream produced more than the {} bytes declared", *response.stream_size));
            }
            remaining -= piece->size();
        }
        return piece;
    }
}

} // namespace

std::string_view to_string(ErrorCode code) noexcept {
    switch (code) {
    case ErrorCode::NoError:
        return "NO_ERROR";
    case ErrorCode::ProtocolError:
        return "PROTOCOL_ERROR";
    case ErrorCode::InternalError:
        return "INTERNAL_ERROR";
    case ErrorCode::FlowControlError:
        return "FLOW_CONTROL_ERROR";
    case ErrorCode::SettingsTimeout:
        return "SETTINGS_TIMEOUT";
    case ErrorCode::StreamClosed:
        return "STREAM_CLOSED";
    case ErrorCode::FrameSizeError:
        return "FRAME_SIZE_ERROR";
    case ErrorCode::RefusedStream:
        return "REFUSED_STREAM";
    case ErrorCode::Cancel:
        return "CANCEL";
    case ErrorCode::CompressionError:
        return "COMPRESSION_ERROR";
    case ErrorCode::ConnectError:
        return "CONNECT_ERROR";
    case ErrorCode::EnhanceYourCalm:
        return "ENHANCE_YOUR_CALM";
    case ErrorCode::InadequateSecurity:
        return "INADEQUATE_SECURITY";
    case ErrorCode::Http11Required:
        return "HTTP_1_1_REQUIRED";
    }
    return "UNKNOWN";
}

/// A connection error: thrown while processing frames, caught by receive(),
/// which sends GOAWAY.
class Session::ConnectionError : public std::runtime_error {
public:
    ConnectionError(ErrorCode error_code, const std::string& reason)
        : std::runtime_error{reason}
        , code{error_code} {}

    ErrorCode code;
};

struct Session::Stream {
    std::uint32_t id = 0;
    Clock::time_point started;
    /// When the request's time (Timeouts::request) started counting: at
    /// its HEADERS, and again when it becomes the uploader, since a stream
    /// waiting its turn can't send its body.
    Clock::time_point timed_from;

    // ---- The request ----
    /// The client may still send on this stream (no END_STREAM yet).
    bool remote_open = true;
    Request request;
    bool method_known = false;
    std::optional<std::uint64_t> content_length;
    std::uint64_t data_received = 0;
    std::int64_t receive_window = default_window;
    std::size_t received_unacknowledged = 0;

    // ---- The response ----
    bool responded = false;
    bool headers_sent = false;
    bool head_only = false;
    Response response;
    /// The body, or the current piece of a streamed body, and how much of
    /// it is sent.
    std::string data;
    std::size_t data_offset = 0;
    /// No more body to come beyond `data`.
    bool body_done = false;
    std::uint64_t stream_remaining = 0; ///< Of a stream of known size.
    std::int64_t send_window = default_window;

    // ---- For the access log ----
    std::string method = "-";
    std::string target = "-";
    std::size_t bytes_sent = 0;
};

// ---- Setting up ------------------------------------------------------------------

Session::Session(const ServerConfig& config, const Router& router)
    : config_{config}
    , router_{router} {
    // The server's SETTINGS: only what differs from the defaults. The
    // receive window is opened with WINDOW_UPDATE rather than
    // SETTINGS_INITIAL_WINDOW_SIZE, which would apply only once the client
    // had acknowledged it.
    std::string settings;
    const auto add = [&](Setting id, std::uint32_t value) {
        put_bytes(settings, static_cast<std::uint16_t>(id), 2);
        put_bytes(settings, value, 4);
    };
    add(Setting::MaxConcurrentStreams, max_concurrent_streams);
    add(Setting::MaxHeaderListSize,
        static_cast<std::uint32_t>(config_.parser_limits.max_header_bytes));
    write_frame(FrameType::Settings, 0, 0, settings);

    std::string increment;
    put_bytes(increment, receive_window - default_window, 4);
    write_frame(FrameType::WindowUpdate, 0, 0, increment);
}

Session::~Session() = default;

// ---- Receiving ---------------------------------------------------------------------

void Session::receive(std::string_view bytes) {
    if (failed_) {
        return;
    }
    input_.append(bytes);
    try {
        process_frames();
    } catch (const ConnectionError& e) {
        fail(e.code, e.what());
    } catch (const hpack::Error& e) {
        fail(ErrorCode::CompressionError, e.what());
    }
}

void Session::process_frames() {
    std::size_t position = 0;
    if (!preface_received_) {
        const std::size_t n = std::min(input_.size(), client_preface.size());
        if (std::string_view{input_}.substr(0, n) != client_preface.substr(0, n)) {
            throw ConnectionError{ErrorCode::ProtocolError, "invalid connection preface"};
        }
        if (n < client_preface.size()) {
            return;
        }
        preface_received_ = true;
        position = client_preface.size();
    }

    const std::string_view input{input_};
    while (!failed_ && input.size() - position >= frame_header_size) {
        const std::string_view header = input.substr(position, frame_header_size);
        const std::size_t length = (std::size_t{static_cast<unsigned char>(header[0])} << 16U) |
                                   (std::size_t{static_cast<unsigned char>(header[1])} << 8U) |
                                   static_cast<unsigned char>(header[2]);
        const auto type = static_cast<std::uint8_t>(header[3]);
        const auto flags = static_cast<std::uint8_t>(header[4]);
        const std::uint32_t stream_id = read32(header, 5) & 0x7FFF'FFFFU;
        if (length > max_frame_size) {
            throw ConnectionError{ErrorCode::FrameSizeError,
                                  "frame larger than SETTINGS_MAX_FRAME_SIZE"};
        }
        if (input.size() - position - frame_header_size < length) {
            break; // The rest of the frame hasn't arrived.
        }
        const std::string_view payload = input.substr(position + frame_header_size, length);
        position += frame_header_size + length;

        if (!settings_received_ &&
            (type != static_cast<std::uint8_t>(FrameType::Settings) || (flags & flag_ack) != 0)) {
            throw ConnectionError{ErrorCode::ProtocolError, "the first frame must be SETTINGS"};
        }
        handle_frame(static_cast<FrameType>(type), flags, stream_id, payload);
    }
    input_.erase(0, position);
}

void Session::handle_frame(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                           std::string_view payload) {
    // A header block must arrive in one piece: nothing may come between a
    // HEADERS frame and its last CONTINUATION.
    if (header_stream_ != 0 && type != FrameType::Continuation) {
        throw ConnectionError{ErrorCode::ProtocolError, "expected CONTINUATION"};
    }
    switch (type) {
    case FrameType::Data:
        on_data(flags, stream_id, payload);
        break;
    case FrameType::Headers:
        on_headers(flags, stream_id, payload);
        break;
    case FrameType::Priority:
        on_priority(stream_id, payload);
        break;
    case FrameType::RstStream:
        on_rst_stream(stream_id, payload);
        break;
    case FrameType::Settings:
        on_settings(flags, stream_id, payload);
        break;
    case FrameType::PushPromise:
        throw ConnectionError{ErrorCode::ProtocolError, "clients can't push"};
    case FrameType::Ping:
        on_ping(flags, stream_id, payload);
        break;
    case FrameType::Goaway:
        on_goaway(stream_id, payload);
        break;
    case FrameType::WindowUpdate:
        on_window_update(stream_id, payload);
        break;
    case FrameType::Continuation:
        on_continuation(flags, stream_id, payload);
        break;
    default:
        break; // Unknown frame types are ignored (section 5.5).
    }
}

void Session::on_settings(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
    if (stream_id != 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "SETTINGS on a stream"};
    }
    if ((flags & flag_ack) != 0) {
        if (!payload.empty()) {
            throw ConnectionError{ErrorCode::FrameSizeError,
                                  "SETTINGS acknowledgement with a payload"};
        }
        return;
    }
    if (payload.size() % 6 != 0) {
        throw ConnectionError{ErrorCode::FrameSizeError, "SETTINGS length not a multiple of 6"};
    }
    for (std::size_t at = 0; at < payload.size(); at += 6) {
        const std::uint16_t id = read16(payload, at);
        const std::uint32_t value = read32(payload, at + 2);
        switch (static_cast<Setting>(id)) {
        case Setting::HeaderTableSize:
            encoder_.set_peer_max_table_size(value);
            break;
        case Setting::EnablePush:
            if (value > 1) {
                throw ConnectionError{ErrorCode::ProtocolError, "SETTINGS_ENABLE_PUSH above 1"};
            }
            break; // This server never pushes.
        case Setting::InitialWindowSize: {
            if (value > max_window) {
                throw ConnectionError{ErrorCode::FlowControlError,
                                      "SETTINGS_INITIAL_WINDOW_SIZE above 2^31-1"};
            }
            // Applies to the streams already open too (section 6.9.2).
            const std::int64_t delta = std::int64_t{value} - peer_initial_window_;
            for (const auto& entry : streams_) {
                Stream& stream = *entry.second;
                stream.send_window += delta;
                if (stream.send_window > max_window) {
                    throw ConnectionError{ErrorCode::FlowControlError,
                                          "a stream window above 2^31-1"};
                }
            }
            peer_initial_window_ = value;
            break;
        }
        case Setting::MaxFrameSize:
            if (value < max_frame_size || value > 0xFF'FFFF) {
                throw ConnectionError{ErrorCode::ProtocolError,
                                      "SETTINGS_MAX_FRAME_SIZE out of range"};
            }
            // Larger frames would only save a few headers; keep the default.
            peer_max_frame_size_ = max_frame_size;
            break;
        case Setting::MaxConcurrentStreams:
        case Setting::MaxHeaderListSize:
        default:
            break; // Limits on what this server sends that it never reaches, or unknown.
        }
    }
    settings_received_ = true;
    write_frame(FrameType::Settings, flag_ack, 0, {});
}

void Session::on_ping(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
    if (stream_id != 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "PING on a stream"};
    }
    if (payload.size() != 8) {
        throw ConnectionError{ErrorCode::FrameSizeError, "PING not 8 bytes"};
    }
    if ((flags & flag_ack) == 0) {
        write_frame(FrameType::Ping, flag_ack, 0, payload);
    }
}

void Session::on_goaway(std::uint32_t stream_id, std::string_view payload) {
    if (stream_id != 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "GOAWAY on a stream"};
    }
    if (payload.size() < 8) {
        throw ConnectionError{ErrorCode::FrameSizeError, "GOAWAY shorter than 8 bytes"};
    }
    // The client is leaving: finish what it has asked for, take nothing new.
    shutdown();
}

void Session::on_window_update(std::uint32_t stream_id, std::string_view payload) {
    if (payload.size() != 4) {
        throw ConnectionError{ErrorCode::FrameSizeError, "WINDOW_UPDATE not 4 bytes"};
    }
    const std::uint32_t increment = read32(payload) & 0x7FFF'FFFFU;
    if (stream_id == 0) {
        if (increment == 0) {
            throw ConnectionError{ErrorCode::ProtocolError, "WINDOW_UPDATE of 0"};
        }
        send_window_ += increment;
        if (send_window_ > max_window) {
            throw ConnectionError{ErrorCode::FlowControlError, "connection window above 2^31-1"};
        }
        return;
    }
    if (is_idle(stream_id)) {
        throw ConnectionError{ErrorCode::ProtocolError, "WINDOW_UPDATE on an idle stream"};
    }
    const auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        return; // A closed stream: the update crossed its end.
    }
    if (increment == 0) {
        reset(stream_id, ErrorCode::ProtocolError);
        return;
    }
    it->second->send_window += increment;
    if (it->second->send_window > max_window) {
        reset(stream_id, ErrorCode::FlowControlError);
    }
}

void Session::on_rst_stream(std::uint32_t stream_id, std::string_view payload) {
    if (stream_id == 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "RST_STREAM on stream 0"};
    }
    if (payload.size() != 4) {
        throw ConnectionError{ErrorCode::FrameSizeError, "RST_STREAM not 4 bytes"};
    }
    if (is_idle(stream_id)) {
        throw ConnectionError{ErrorCode::ProtocolError, "RST_STREAM on an idle stream"};
    }
    const auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        return;
    }
    // Opening streams only to cancel them makes the server do work (route
    // the request) that the client never waits for: the "rapid reset"
    // attack (CVE-2023-44487). Allow some, then only while most streams
    // are allowed to finish.
    ++client_resets_;
    if (client_resets_ > reset_allowance && client_resets_ * 2 > streams_opened_) {
        throw ConnectionError{ErrorCode::EnhanceYourCalm, "too many streams reset"};
    }
    const Stream& stream = *it->second;
    if (stream.headers_sent) {
        detail::log_access(
            config_, stream.method, stream.target, stream.response.status, stream.bytes_sent,
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - stream.started));
    }
    close_stream(stream_id);
}

void Session::on_priority(std::uint32_t stream_id, std::string_view payload) {
    if (stream_id == 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "PRIORITY on stream 0"};
    }
    if (payload.size() != 5) {
        reset(stream_id, ErrorCode::FrameSizeError);
        return;
    }
    // RFC 9113 deprecates priorities; this server ignores them, but a
    // stream can't depend on itself.
    if ((read32(payload) & 0x7FFF'FFFFU) == stream_id) {
        reset(stream_id, ErrorCode::ProtocolError);
    }
}

void Session::on_headers(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
    if (stream_id == 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "HEADERS on stream 0"};
    }
    if (stream_id % 2 == 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "a client stream with an even ID"};
    }
    std::size_t start = 0;
    std::size_t padding = 0;
    if ((flags & flag_padded) != 0) {
        if (payload.empty()) {
            throw ConnectionError{ErrorCode::FrameSizeError, "HEADERS too short for its padding"};
        }
        padding = static_cast<unsigned char>(payload[0]);
        start = 1;
    }
    header_self_dependent_ = false;
    if ((flags & flag_priority) != 0) {
        if (payload.size() < start + 5) {
            throw ConnectionError{ErrorCode::FrameSizeError, "HEADERS too short for its priority"};
        }
        header_self_dependent_ = (read32(payload, start) & 0x7FFF'FFFFU) == stream_id;
        start += 5;
    }
    if (padding > payload.size() - start) {
        throw ConnectionError{ErrorCode::ProtocolError, "HEADERS padding longer than the frame"};
    }
    header_stream_ = stream_id;
    header_flags_ = flags;
    header_block_.assign(payload.substr(start, payload.size() - start - padding));
    if ((flags & flag_end_headers) != 0) {
        header_block_done();
    }
}

void Session::on_continuation(std::uint8_t flags, std::uint32_t stream_id,
                              std::string_view payload) {
    if (header_stream_ == 0 || stream_id != header_stream_) {
        throw ConnectionError{ErrorCode::ProtocolError, "CONTINUATION without its HEADERS"};
    }
    // A header block can't be decoded until it is whole, so its size must
    // be capped here: endless CONTINUATIONs would otherwise grow it
    // without bound (the 2024 "CONTINUATION flood").
    const std::size_t limit =
        std::max<std::size_t>(std::size_t{64} * 1024, 2 * config_.parser_limits.max_header_bytes);
    if (header_block_.size() + payload.size() > limit) {
        throw ConnectionError{ErrorCode::EnhanceYourCalm, "header block too large"};
    }
    header_block_.append(payload);
    if ((flags & flag_end_headers) != 0) {
        header_block_done();
    }
}

void Session::header_block_done() {
    const std::uint32_t id = std::exchange(header_stream_, 0);
    const bool end_stream = (header_flags_ & flag_end_stream) != 0;
    const std::string block = std::exchange(header_block_, {});
    // Every block is decoded, even one about to be refused: the decoder's
    // table must follow the client's encoder.
    hpack::DecodedBlock decoded = decoder_.decode(block, config_.parser_limits.max_header_bytes);

    if (const auto it = streams_.find(id); it != streams_.end()) {
        Stream& stream = *it->second;
        if (!stream.remote_open) {
            reset(id, ErrorCode::StreamClosed);
        } else if (!end_stream) {
            reset(id, ErrorCode::ProtocolError); // Trailers must end the stream.
        } else if (decoded.too_large) {
            stream.remote_open = false;
            if (!stream.responded) {
                respond(stream, Response::error(Status::RequestHeaderFieldsTooLarge));
            }
        } else {
            request_trailers(stream, std::move(decoded.fields));
        }
        return;
    }
    if (ignored_after_goaway(id)) {
        return;
    }
    if (id <= last_stream_id_) {
        if (recently_reset(id)) {
            return; // Sent before the client saw the reset.
        }
        throw ConnectionError{ErrorCode::StreamClosed, "HEADERS on a closed stream"};
    }

    // A new stream.
    last_stream_id_ = id;
    if (goaway_sent_) {
        // Beyond the GOAWAY's last stream: ignored, as its later frames will
        // be (section 6.8). Nothing is kept for it, so a client can't grow
        // memory by opening streams while an old one finishes.
        return;
    }
    if (streams_.size() >= max_concurrent_streams) {
        reset(id, ErrorCode::RefusedStream);
        return;
    }
    if (header_self_dependent_) {
        reset(id, ErrorCode::ProtocolError);
        return;
    }
    ++streams_opened_;
    auto owned = std::make_unique<Stream>();
    Stream& stream = *owned;
    stream.id = id;
    stream.started = Clock::now();
    stream.timed_from = stream.started;
    stream.send_window = peer_initial_window_;
    stream.remote_open = !end_stream;
    streams_.emplace(id, std::move(owned));
    progress_ = Clock::now();

    if (decoded.too_large) {
        respond(stream, Response::error(Status::RequestHeaderFieldsTooLarge));
        return;
    }
    request_headers(stream, std::move(decoded.fields));
    if (!streams_.contains(id) || stream.responded) {
        return; // Reset as malformed, or already answered.
    }
    if (end_stream) {
        if (stream.content_length.value_or(0) != 0) {
            reset(id, ErrorCode::ProtocolError); // A length, but no body (section 8.1.1).
            return;
        }
        request_complete(stream);
    } else {
        send_continue(stream);
        promote_uploader(); // A body is coming: this may be its turn.
    }
}

void Session::send_continue(Stream& stream) {
    // As over HTTP/1.1 (RFC 9110, section 10.1.1): a client may wait for
    // 100 before sending its body. Sent in a HEADERS frame of its own,
    // without END_STREAM (section 8.1).
    const auto expect = stream.request.headers.get("expect");
    if (!expect || !detail::iequals(*expect, "100-continue") ||
        stream.content_length.value_or(1) == 0) {
        return;
    }
    const std::vector<HeaderField> fields{{.name = ":status", .value = "100"}};
    std::string block;
    encoder_.encode(fields, block);
    write_frame(FrameType::Headers, flag_end_headers, stream.id, block);
}

/// A request's pseudo-header fields (section 8.3.1).
struct Session::PseudoHeaders {
    std::optional<std::string> method;
    std::optional<std::string> scheme;
    std::optional<std::string> path;
    std::optional<std::string> authority;

    /// Where the field `name` goes; null if it isn't one of the four.
    std::optional<std::string>* slot(std::string_view name) {
        if (name == ":method") {
            return &method;
        }
        if (name == ":scheme") {
            return &scheme;
        }
        if (name == ":path") {
            return &path;
        }
        if (name == ":authority") {
            return &authority;
        }
        return nullptr;
    }
};

void Session::request_headers(Stream& stream, std::vector<HeaderField> fields) {
    PseudoHeaders pseudo;
    if (!take_request_fields(stream, fields, pseudo)) {
        return;
    }
    // Malformed (sections 8.1.1 and 8.3.1): the stream is reset.
    if (!pseudo.method || !pseudo.scheme || !pseudo.path ||
        !request_line_ok(*pseudo.method, *pseudo.scheme, *pseudo.path, pseudo.authority)) {
        reset(stream.id, ErrorCode::ProtocolError);
        return;
    }
    Request& request = stream.request;
    const std::size_t hosts = request.headers.count("host");
    if (pseudo.authority && hosts == 1 &&
        !detail::iequals(request.headers.get("host").value_or(""), *pseudo.authority)) {
        reset(stream.id, ErrorCode::ProtocolError); // Two different hosts (section 8.3.1).
        return;
    }
    if (pseudo.authority && hosts == 0) {
        request.headers.add("host", *pseudo.authority);
    }
    // As over HTTP/1.1, Host included. Cookie counts once: browsers split
    // it into many fields over HTTP/2 only for compression.
    if (request.headers.size() > config_.parser_limits.max_header_count) {
        respond(stream, Response::error(Status::RequestHeaderFieldsTooLarge));
        return;
    }

    // As over HTTP/1.1, where the request line has the same limit.
    if (pseudo.path->size() > config_.parser_limits.max_request_line) {
        respond(stream, Response::error(Status::UriTooLong));
        return;
    }
    request.version = Version::Http2;
    request.target = *pseudo.path;
    stream.method = *pseudo.method;
    stream.target = *pseudo.path;
    const std::optional<Method> parsed = parse_method(*pseudo.method);
    if (!parsed) {
        respond(stream, Response::error(Status::NotImplemented)); // CONNECT, among others.
        return;
    }
    request.method = *parsed;
    stream.method_known = true;
    // As over HTTP/1.1: exactly one host, from :authority or Host.
    if (request.headers.count("host") != 1) {
        respond(stream, Response::error(Status::BadRequest));
        return;
    }
    static_cast<void>(take_request_path(stream, *pseudo.path));
}

bool Session::take_request_fields(Stream& stream, std::vector<HeaderField>& fields,
                                  PseudoHeaders& pseudo) {
    // Malformed (section 8.1.1): the stream is reset.
    const auto malformed = [&] {
        reset(stream.id, ErrorCode::ProtocolError);
        return false;
    };
    std::string cookies;
    bool regular_seen = false;
    for (HeaderField& field : fields) {
        if (field.name.starts_with(':')) {
            std::optional<std::string>* slot = pseudo.slot(field.name);
            // Pseudo-headers come first, once each, and only these four.
            if (slot == nullptr || slot->has_value() || regular_seen) {
                return malformed();
            }
            *slot = std::move(field.value);
            continue;
        }
        regular_seen = true;
        if (!is_valid_name(field.name) || !is_valid_value(field.value) ||
            is_connection_specific(field.name) ||
            (field.name == "te" && field.value != "trailers")) {
            return malformed();
        }
        if (field.name == "content-length") {
            const auto length = parse_length(field.value);
            if (!length || (stream.content_length && *stream.content_length != *length)) {
                return malformed();
            }
            stream.content_length = length;
        }
        if (field.name == "cookie") {
            // Sent as separate fields for better compression; joined for the
            // handler, as one HTTP/1.1 Cookie field (section 8.2.3).
            cookies += cookies.empty() ? "" : "; ";
            cookies += field.value;
            continue;
        }
        stream.request.headers.add(std::move(field.name), std::move(field.value));
    }
    if (!cookies.empty()) {
        stream.request.headers.add("cookie", std::move(cookies));
    }
    return true;
}

bool Session::take_request_path(Stream& stream, const std::string& path) {
    Request& request = stream.request;
    if (path == "*") {
        if (request.method != Method::Options) {
            respond(stream, Response::error(Status::BadRequest));
            return false;
        }
        request.path = "*";
        return true;
    }
    const auto question = path.find('?');
    const std::string_view raw_path = std::string_view{path}.substr(0, question);
    if (question != std::string::npos) {
        request.query = path.substr(question + 1);
    }
    std::optional<std::string> decoded = percent_decode(raw_path, UrlComponent::Path);
    // As in RequestParser: an origin-form path, with no NUL once decoded.
    if (!raw_path.starts_with('/') || !decoded || decoded->find('\0') != std::string::npos) {
        respond(stream, Response::error(Status::BadRequest));
        return false;
    }
    request.path = std::move(*decoded);
    return true;
}

void Session::request_trailers(Stream& stream, std::vector<HeaderField> fields) {
    for (HeaderField& field : fields) {
        if (field.name.starts_with(':') || !is_valid_name(field.name) ||
            !is_valid_value(field.value) || is_connection_specific(field.name)) {
            reset(stream.id, ErrorCode::ProtocolError);
            return;
        }
        stream.request.trailers.add(std::move(field.name), std::move(field.value));
    }
    stream.remote_open = false;
    if (stream.request.headers.size() + stream.request.trailers.size() >
        config_.parser_limits.max_header_count) {
        respond(stream, Response::error(Status::RequestHeaderFieldsTooLarge));
        return;
    }
    if (stream.content_length && *stream.content_length != stream.data_received) {
        reset(stream.id, ErrorCode::ProtocolError);
        return;
    }
    request_complete(stream);
}

void Session::on_data(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload) {
    if (stream_id == 0) {
        throw ConnectionError{ErrorCode::ProtocolError, "DATA on stream 0"};
    }
    const std::string_view data = (flags & flag_padded) != 0 ? strip_padding(payload) : payload;

    // The whole frame, padding included, counts against both windows.
    const std::size_t length = payload.size();
    if (std::cmp_greater(length, receive_window_)) {
        throw ConnectionError{ErrorCode::FlowControlError, "DATA beyond the connection window"};
    }
    receive_window_ -= static_cast<std::int64_t>(length);

    if (ignored_after_goaway(stream_id)) {
        consume_connection_window(length);
        return;
    }
    const auto it = streams_.find(stream_id);
    if (it == streams_.end()) {
        if (is_idle(stream_id)) {
            throw ConnectionError{ErrorCode::ProtocolError, "DATA on an idle stream"};
        }
        if (!recently_reset(stream_id)) {
            reset(stream_id, ErrorCode::StreamClosed);
        }
        consume_connection_window(length);
        return;
    }
    Stream& stream = *it->second;
    if (!stream.remote_open) {
        reset(stream_id, ErrorCode::StreamClosed);
        consume_connection_window(length);
        return;
    }
    if (std::cmp_greater(length, stream.receive_window)) {
        reset(stream_id, ErrorCode::FlowControlError);
        consume_connection_window(length);
        return;
    }
    stream.receive_window -= static_cast<std::int64_t>(length);
    stream.data_received += data.size();
    const bool end_stream = (flags & flag_end_stream) != 0;
    if (stream.content_length && (stream.data_received > *stream.content_length ||
                                  (end_stream && stream.data_received != *stream.content_length))) {
        reset(stream_id, ErrorCode::ProtocolError);
        consume_connection_window(length);
        return;
    }

    if (!stream.responded) {
        append_body(stream, data, length, end_stream);
    }
    if (end_stream) {
        stream.remote_open = false;
        if (!stream.responded) {
            request_complete(stream);
        }
    }
    consume_connection_window(length);
}

std::string_view Session::strip_padding(std::string_view payload) {
    if (payload.empty()) {
        throw ConnectionError{ErrorCode::FrameSizeError, "DATA too short for its padding"};
    }
    const std::size_t padding = static_cast<unsigned char>(payload[0]);
    if (padding >= payload.size()) {
        throw ConnectionError{ErrorCode::ProtocolError, "DATA padding longer than the frame"};
    }
    return payload.substr(1, payload.size() - 1 - padding);
}

void Session::append_body(Stream& stream, std::string_view data, std::size_t length,
                          bool end_stream) {
    if (stream.request.body.size() + data.size() > config_.parser_limits.max_body_bytes) {
        // Answered now; the rest of the body is discarded as it comes, and
        // the stream reset once the 413 is out.
        respond(stream, Response::error(Status::ContentTooLarge));
        return;
    }
    stream.request.body.append(data);
    stream.received_unacknowledged += length;
    // Only the uploader's window reopens; the others wait their turn.
    if (stream.id == uploader_ && !end_stream &&
        stream.received_unacknowledged >= receive_window / 2) {
        std::string increment;
        put_bytes(increment, stream.received_unacknowledged, 4);
        write_frame(FrameType::WindowUpdate, 0, stream.id, increment);
        stream.receive_window += static_cast<std::int64_t>(stream.received_unacknowledged);
        stream.received_unacknowledged = 0;
    }
}

void Session::consume_connection_window(std::size_t length) {
    received_unacknowledged_ += length;
    if (received_unacknowledged_ >= receive_window / 2) {
        std::string increment;
        put_bytes(increment, received_unacknowledged_, 4);
        write_frame(FrameType::WindowUpdate, 0, 0, increment);
        receive_window_ += static_cast<std::int64_t>(received_unacknowledged_);
        received_unacknowledged_ = 0;
    }
}

void Session::promote_uploader() {
    if (uploader_ != 0) {
        return;
    }
    // The oldest first: stream IDs rise with time.
    const auto it = std::ranges::find_if(streams_, [](const auto& entry) {
        return entry.second->remote_open && !entry.second->responded;
    });
    if (it == streams_.end()) {
        return;
    }
    Stream& stream = *it->second;
    uploader_ = stream.id;
    stream.timed_from = Clock::now(); // Its turn: from now, it can send.
    // Open its window to the full receive window.
    if (std::cmp_less(stream.receive_window, receive_window)) {
        const auto increment = static_cast<std::uint32_t>(receive_window - stream.receive_window);
        std::string payload;
        put_bytes(payload, increment, 4);
        write_frame(FrameType::WindowUpdate, 0, stream.id, payload);
        stream.receive_window = receive_window;
    }
    stream.received_unacknowledged = 0;
}

void Session::request_complete(Stream& stream) {
    if (stream.responded) {
        return;
    }
    // Handlers run here, on the event loop's thread, as with HTTP/1.1.
    // Router::handle turns a handler's exception into a 500.
    respond(stream, router_.handle(stream.request));
}

// ---- Sending -----------------------------------------------------------------------

void Session::respond(Stream& stream, Response response) {
    // The handler has the body done with; a body still arriving is
    // discarded from here on, and the next upload may go ahead.
    std::string{}.swap(stream.request.body);
    stream.responded = true;
    if (stream.id == uploader_) {
        uploader_ = 0;
        promote_uploader();
    }
    stream.head_only = stream.method_known && stream.request.method == Method::Head;
    stream.response = std::move(response);
    // The header block is encoded when it is sent, by take_output(): HPACK
    // blocks must be decoded in the order they were encoded.
}

std::string Session::take_output(std::size_t limit) {
    if (failed_) {
        return std::exchange(output_, {});
    }
    std::vector<std::uint32_t> ids;
    ids.reserve(streams_.size());
    for (const auto& [id, stream] : streams_) {
        ids.push_back(id);
    }
    bool sent = false; // Any response bytes, as progress.
    // Headers first, in stream order, for every response that is ready.
    for (const std::uint32_t id : ids) {
        const auto it = streams_.find(id);
        if (it != streams_.end() && it->second->responded && !it->second->headers_sent) {
            send_headers(*it->second);
            sent = true;
        }
    }
    // Then DATA, a frame per stream in turn, starting after the stream
    // that sent last time, so that no response starves the others.
    for (bool progress = true; progress && output_.size() < limit;) {
        progress = false;
        ids.clear();
        for (auto it = streams_.upper_bound(next_to_send_); it != streams_.end(); ++it) {
            ids.push_back(it->first);
        }
        for (auto it = streams_.begin(); it != streams_.end() && it->first <= next_to_send_; ++it) {
            ids.push_back(it->first);
        }
        for (const std::uint32_t id : ids) {
            if (output_.size() >= limit) {
                break;
            }
            const auto it = streams_.find(id);
            if (it != streams_.end() && send_data(*it->second, limit - output_.size())) {
                next_to_send_ = id;
                progress = true;
                sent = true;
            }
        }
    }
    if (sent) {
        progress_ = Clock::now();
    }
    return std::exchange(output_, {});
}

void Session::send_headers(Stream& stream) {
    std::vector<HeaderField> fields;
    try {
        fields = response_fields(stream.response);
    } catch (const std::invalid_argument& e) {
        // A handler produced an invalid header: answer 500 instead.
        detail::report_error(config_, "invalid response", e.what());
        stream.response = Response::error(Status::InternalServerError);
        fields = response_fields(stream.response);
    }
    std::string block;
    encoder_.encode(fields, block);

    Response& response = stream.response;
    const bool body = !stream.head_only && allows_body(response.status) &&
                      (response.stream || !response.body.empty());
    // HEADERS, then CONTINUATION frames if the block is larger than a frame.
    // (A block is never empty: it has :status.)
    std::string_view rest = block;
    for (bool first = true; !rest.empty(); first = false) {
        const std::string_view piece = rest.substr(0, peer_max_frame_size_);
        rest.remove_prefix(piece.size());
        std::uint8_t flags = rest.empty() ? flag_end_headers : 0;
        if (first && !body) {
            flags |= flag_end_stream;
        }
        write_frame(first ? FrameType::Headers : FrameType::Continuation, flags, stream.id, piece);
    }
    stream.bytes_sent += block.size();
    stream.headers_sent = true;

    if (!body) {
        finish(stream);
        return;
    }
    if (response.stream) {
        stream.stream_remaining = response.stream_size.value_or(0);
    } else {
        stream.data = std::move(response.body);
        stream.body_done = true;
    }
}

bool Session::send_data(Stream& stream, std::size_t budget) {
    if (!stream.headers_sent) {
        return false;
    }
    if (send_window_ <= 0 || stream.send_window <= 0) {
        return false;
    }
    // Pull the next piece of a streamed body once the last is sent.
    if (stream.data_offset == stream.data.size() && !stream.body_done) {
        stream.data.clear();
        stream.data_offset = 0;
        try {
            std::optional<std::string> piece =
                next_body_piece(stream.response, stream.stream_remaining);
            stream.body_done = !piece;
            stream.data = std::move(piece).value_or(std::string{});
        } catch (const std::exception& e) {
            // The headers are out, so the response can only be abandoned:
            // a reset tells the client it is incomplete.
            detail::report_error(config_, "response body failed", e.what());
            reset(stream.id, ErrorCode::InternalError);
            return true;
        } catch (...) {
            detail::report_error(config_, "response body failed", "unknown exception");
            reset(stream.id, ErrorCode::InternalError);
            return true;
        }
    }

    const std::size_t available = stream.data.size() - stream.data_offset;
    const std::size_t n = std::min(
        {available, peer_max_frame_size_, std::max<std::size_t>(budget, 1),
         static_cast<std::size_t>(send_window_), static_cast<std::size_t>(stream.send_window)});
    const bool end = n == available && stream.body_done;
    if (n == 0 && !end) {
        return false;
    }
    write_frame(FrameType::Data, end ? flag_end_stream : 0, stream.id,
                std::string_view{stream.data}.substr(stream.data_offset, n));
    stream.data_offset += n;
    stream.bytes_sent += n;
    send_window_ -= static_cast<std::int64_t>(n);
    stream.send_window -= static_cast<std::int64_t>(n);
    if (end) {
        finish(stream);
    }
    return true;
}

void Session::finish(Stream& stream) {
    detail::log_access(
        config_, stream.method, stream.target, stream.response.status, stream.bytes_sent,
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - stream.started));
    const std::uint32_t id = stream.id;
    if (stream.remote_open) {
        // Answered before the request finished arriving (a 413, a 408): tell
        // the client to stop sending (section 8.1).
        reset(id, ErrorCode::NoError);
        return;
    }
    close_stream(id);
}

void Session::reset(std::uint32_t stream_id, ErrorCode code) {
    std::string payload;
    put_bytes(payload, static_cast<std::uint32_t>(code), 4);
    write_frame(FrameType::RstStream, 0, stream_id, payload);
    reset_streams_.push_back(stream_id);
    if (reset_streams_.size() > remembered_resets) {
        reset_streams_.pop_front();
    }
    close_stream(stream_id);
}

bool Session::is_idle(std::uint32_t stream_id) const noexcept {
    // Even IDs are the server's, and this server opens none (section 5.1.1).
    return stream_id % 2 == 0 || stream_id > last_stream_id_;
}

bool Session::ignored_after_goaway(std::uint32_t stream_id) const noexcept {
    return goaway_sent_ && stream_id > goaway_last_stream_ && stream_id <= last_stream_id_ &&
           stream_id % 2 == 1;
}

bool Session::request_timed(const Stream& stream) const noexcept {
    // A stream waiting for its turn to upload, its window used up, isn't
    // timed: it can't send until it becomes the uploader.
    return stream.remote_open && !stream.responded &&
           (stream.id == uploader_ || stream.receive_window > 0);
}

bool Session::recently_reset(std::uint32_t stream_id) const noexcept {
    return std::ranges::find(reset_streams_, stream_id) != reset_streams_.end();
}

void Session::close_stream(std::uint32_t stream_id) {
    if (streams_.erase(stream_id) == 0) {
        return;
    }
    progress_ = Clock::now();
    if (stream_id == uploader_) {
        uploader_ = 0;
        promote_uploader();
    }
}

void Session::fail(ErrorCode code, std::string_view reason) {
    // GOAWAY with the last stream this side processed; its debug data is
    // the reason, for whoever reads a packet capture.
    // A second GOAWAY may not name a later stream than the first did.
    std::string payload;
    put_bytes(payload, goaway_sent_ ? goaway_last_stream_ : last_stream_id_, 4);
    put_bytes(payload, static_cast<std::uint32_t>(code), 4);
    payload += reason;
    write_frame(FrameType::Goaway, 0, 0, payload);
    if (!goaway_sent_) {
        goaway_last_stream_ = last_stream_id_;
    }
    goaway_sent_ = true;
    failed_ = true;
    streams_.clear();
    header_stream_ = 0;
    input_.clear();
}

void Session::shutdown() {
    if (goaway_sent_) {
        return;
    }
    std::string payload;
    put_bytes(payload, last_stream_id_, 4);
    put_bytes(payload, static_cast<std::uint32_t>(ErrorCode::NoError), 4);
    write_frame(FrameType::Goaway, 0, 0, payload);
    goaway_last_stream_ = last_stream_id_;
    goaway_sent_ = true;
}

void Session::write_frame(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                          std::string_view payload) {
    put_bytes(output_, payload.size(), 3);
    output_.push_back(static_cast<char>(type));
    output_.push_back(static_cast<char>(flags));
    put_bytes(output_, stream_id, 4);
    output_ += payload;
}

// ---- State -------------------------------------------------------------------------

bool Session::wants_to_write() const noexcept {
    if (!output_.empty()) {
        return true;
    }
    if (failed_) {
        return false;
    }
    return std::ranges::any_of(streams_, [this](const auto& entry) {
        const Stream& stream = *entry.second;
        if (stream.responded && !stream.headers_sent) {
            return true;
        }
        return stream.headers_sent && send_window_ > 0 && stream.send_window > 0;
    });
}

bool Session::finished() const noexcept {
    return failed_ || (goaway_sent_ && streams_.empty() && header_stream_ == 0);
}

bool Session::idle() const noexcept {
    return streams_.empty() && header_stream_ == 0;
}

std::optional<Session::Clock::time_point> Session::next_deadline() const {
    std::optional<Clock::time_point> soonest;
    for (const auto& [id, stream] : streams_) {
        if (request_timed(*stream)) {
            const auto deadline = stream->timed_from + config_.timeouts.request;
            if (!soonest || deadline < *soonest) {
                soonest = deadline;
            }
        }
    }
    return soonest;
}

void Session::expire(Clock::time_point now) {
    for (const auto& [id, stream] : streams_) {
        if (request_timed(*stream) && stream->timed_from + config_.timeouts.request <= now) {
            respond(*stream, Response::error(Status::RequestTimeout));
        }
    }
}

} // namespace http::http2
