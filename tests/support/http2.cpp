#include "support/http2.hpp"

#include <array>
#include <stdexcept>
#include <system_error>

namespace http::test::h2 {

using http2::ErrorCode;
using http2::FrameType;

namespace {

void put(std::string& out, std::uint64_t value, unsigned bytes) {
    for (unsigned i = bytes; i-- > 0;) {
        out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    }
}

} // namespace

std::string frame(FrameType type, unsigned flags, std::uint32_t stream, std::string_view payload) {
    std::string out;
    put(out, payload.size(), 3);
    out.push_back(static_cast<char>(type));
    out.push_back(static_cast<char>(flags));
    put(out, stream, 4);
    out += payload;
    return out;
}

std::string settings(const std::vector<std::pair<std::uint16_t, std::uint32_t>>& values) {
    std::string payload;
    for (const auto& [id, value] : values) {
        put(payload, id, 2);
        put(payload, value, 4);
    }
    return frame(FrameType::Settings, 0, 0, payload);
}

std::string u32(std::uint32_t value) {
    std::string out;
    put(out, value, 4);
    return out;
}

std::uint32_t get32(std::string_view bytes, std::size_t at) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        value = (value << 8U) | static_cast<unsigned char>(bytes.at(at + i));
    }
    return value;
}

std::vector<Frame> take_frames(std::string& buffer) {
    std::vector<Frame> frames;
    std::size_t at = 0;
    while (buffer.size() - at >= 9) {
        const std::size_t length = (std::size_t{static_cast<unsigned char>(buffer[at])} << 16U) |
                                   (std::size_t{static_cast<unsigned char>(buffer[at + 1])} << 8U) |
                                   static_cast<unsigned char>(buffer[at + 2]);
        if (buffer.size() - at - 9 < length) {
            break;
        }
        frames.push_back({.type = static_cast<FrameType>(buffer[at + 3]),
                          .flags = static_cast<std::uint8_t>(buffer[at + 4]),
                          .stream = get32(buffer, at + 5) & 0x7FFF'FFFFU,
                          .payload = buffer.substr(at + 9, length)});
        at += 9 + length;
    }
    buffer.erase(0, at);
    return frames;
}

std::vector<HeaderField> request_fields(std::string method, std::string path,
                                        std::vector<HeaderField> extra) {
    std::vector<HeaderField> fields{{.name = ":method", .value = std::move(method)},
                                    {.name = ":scheme", .value = "https"},
                                    {.name = ":path", .value = std::move(path)},
                                    {.name = ":authority", .value = "example.com"}};
    fields.insert(fields.end(), extra.begin(), extra.end());
    return fields;
}

std::optional<std::string> StreamResponse::get(std::string_view name) const {
    for (const HeaderField& field : fields) {
        if (field.name == name) {
            return field.value;
        }
    }
    return std::nullopt;
}

std::string StreamResponse::status() const {
    return get(":status").value_or("none");
}

void Tracker::track(const Frame& f) {
    switch (f.type) {
    case FrameType::Headers:
    case FrameType::Continuation:
        header_block_ += f.payload;
        if ((f.flags & end_headers) != 0) {
            responses_[f.stream].fields =
                decoder_.decode(std::exchange(header_block_, {}), std::size_t{1} << 20U).fields;
        }
        if (f.type == FrameType::Headers && (f.flags & end_stream) != 0) {
            responses_[f.stream].ended = true;
        }
        break;
    case FrameType::Data:
        responses_[f.stream].body += f.payload;
        if ((f.flags & end_stream) != 0) {
            responses_[f.stream].ended = true;
        }
        break;
    case FrameType::RstStream:
        responses_[f.stream].reset = static_cast<ErrorCode>(get32(f.payload));
        break;
    case FrameType::Goaway:
        goaways_.push_back(f);
        break;
    default:
        break;
    }
}

std::optional<ErrorCode> Tracker::goaway_code() const {
    if (goaways_.empty()) {
        return std::nullopt;
    }
    return static_cast<ErrorCode>(get32(goaways_.back().payload, 4));
}

Client::Client(ByteReader read, Writer write)
    : read_{std::move(read)}
    , write_{std::move(write)} {}

void Client::start(const std::string& client_settings) {
    send(std::string{http2::client_preface} + client_settings);
}

std::string Client::block(const std::vector<HeaderField>& fields) {
    std::string out;
    encoder_.encode(fields, out);
    return out;
}

void Client::send_request(std::uint32_t stream, const std::vector<HeaderField>& fields,
                          std::optional<std::string> body) {
    send(frame(FrameType::Headers, end_headers | (body ? 0U : end_stream), stream, block(fields)));
    if (body) {
        send(frame(FrameType::Data, end_stream, stream, *body));
    }
}

bool Client::read_more() {
    std::array<std::byte, 16384> chunk{};
    std::error_code ec;
    const std::size_t n = read_(chunk, ec);
    if (ec) {
        if (ec == std::errc::connection_reset) {
            return false;
        }
        throw std::system_error(ec, "reading HTTP/2 frames");
    }
    if (n == 0) {
        return false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
    buffer_.append(reinterpret_cast<const char*>(chunk.data()), n);
    for (const Frame& f : take_frames(buffer_)) {
        tracker_.track(f);
    }
    return true;
}

const StreamResponse& Client::await(std::uint32_t stream) {
    for (;;) {
        const StreamResponse& response = tracker_.response(stream);
        if (response.ended || response.reset) {
            return response;
        }
        if (!read_more()) {
            throw std::runtime_error("the connection closed before the response ended");
        }
    }
}

std::optional<ErrorCode> Client::await_goaway() {
    while (tracker_.goaways().empty() && read_more()) {
    }
    return tracker_.goaway_code();
}

bool Client::closed() {
    try {
        while (read_more()) {
        }
        return true;
    } catch (const std::system_error&) {
        return false; // Timed out: still open.
    }
}

} // namespace http::test::h2
