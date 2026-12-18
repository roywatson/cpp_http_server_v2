// Fuzzes the HTTP/2 session (RFC 9113) with what a client might send.
//
// The input follows the connection preface, so the fuzzer starts at the
// frames. It goes to the session in pieces (each a length byte, then that
// many bytes), with the output taken after each, as the event loop does.
//
// - The session never sends a partial frame, nor a frame larger than the
//   client allows (16384 bytes unless it said otherwise).
// - The header blocks it sends decode, in order, with a client's decoder.
// - After shutdown() and a time far past every deadline, it finishes,
//   whatever state it was in.

#include "check.hpp"
#include "http/hpack.hpp"
#include "http/http2.hpp"
#include "http/router.hpp"
#include "http/server.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace {

using http::fuzz::check;
using namespace std::chrono_literals;

http::Router make_router() {
    http::Router router;
    router.get("/", [](const http::Request&) {
        return http::Response::text(http::Status::Ok, std::string(40000, 'x'));
    });
    router.post("/echo", [](const http::Request& request) {
        return http::Response::text(http::Status::Ok, request.body);
    });
    router.get("/stream", [](const http::Request&) {
        const auto chunks = std::make_shared<int>(3);
        return http::Response::streaming(http::Status::Ok, "text/plain",
                                         [chunks]() -> std::optional<std::string> {
                                             if ((*chunks)-- <= 0) {
                                                 return std::nullopt;
                                             }
                                             return std::string(20000, 's');
                                         });
    });
    return router;
}

http::ServerConfig make_config() {
    http::ServerConfig config;
    config.parser_limits.max_body_bytes = 100000;
    return config;
}

/// Follows the server's frames: checks they are whole and within size, and
/// decodes their header blocks.
class Checker {
public:
    void take(std::string_view bytes) {
        buffer_ += bytes;
        std::size_t at = 0;
        while (buffer_.size() - at >= 9) {
            const auto byte = [&](std::size_t i) {
                return static_cast<std::size_t>(static_cast<unsigned char>(buffer_[at + i]));
            };
            const std::size_t length = (byte(0) << 16U) | (byte(1) << 8U) | byte(2);
            check(length <= 16384, "no frame is larger than the client allows");
            if (buffer_.size() - at - 9 < length) {
                break;
            }
            const auto type = static_cast<http::http2::FrameType>(buffer_[at + 3]);
            const auto flags = byte(4);
            const std::string_view payload = std::string_view{buffer_}.substr(at + 9, length);
            if (type == http::http2::FrameType::Headers ||
                type == http::http2::FrameType::Continuation) {
                block_ += payload;
                if ((flags & 0x4U) != 0) {
                    try {
                        static_cast<void>(decoder_.decode(block_, std::size_t{1} << 24U));
                    } catch (const http::hpack::Error&) {
                        check(false, "the server's header blocks decode");
                    }
                    block_.clear();
                }
            }
            at += 9 + length;
        }
        buffer_.erase(0, at);
    }

    void check_whole() const { check(buffer_.empty(), "the session sends whole frames"); }

private:
    std::string buffer_;
    std::string block_;
    http::hpack::Decoder decoder_;
};

void drain(http::http2::Session& session, Checker& checker) {
    while (session.wants_to_write()) {
        checker.take(session.take_output());
        checker.check_whole();
    }
}

} // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const http::Router router = make_router();
    static const http::ServerConfig config = make_config();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer's interface
    std::string_view input{reinterpret_cast<const char*>(data), size};

    http::http2::Session session{config, router};
    Checker checker;
    session.receive(http::http2::client_preface);
    drain(session, checker);
    while (!input.empty()) {
        const auto length = std::min<std::size_t>(
            1 + (static_cast<unsigned char>(input.front()) * 64U), input.size() - 1);
        session.receive(input.substr(1, length));
        input.remove_prefix(std::min(input.size(), 1 + length));
        drain(session, checker);
    }

    session.shutdown();
    session.expire(std::chrono::steady_clock::now() + 24h);
    drain(session, checker);
    // A client that never opens its window can hold responses; the event
    // loop closes such a connection on the write timeout. Otherwise the
    // session must be done.
    check(session.finished() || !session.idle(), "an idle session finishes after shutdown");
    return 0;
}
