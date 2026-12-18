#pragma once

// HTTP/2 (RFC 9113): the server side of one connection, without I/O.

#include "http/config.hpp"

#if !HTTP_ENABLE_HTTP2
#error "http/http2.hpp needs HTTP/2 built in: configure with -DHTTP_ENABLE_HTTP2=ON"
#endif

#include "http/hpack.hpp"
#include "http/router.hpp"
#include "http/server.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace http::http2 {

/// What a client sends first on an HTTP/2 connection, before its SETTINGS.
inline constexpr std::string_view client_preface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

enum class FrameType : std::uint8_t {
    Data = 0x0,
    Headers = 0x1,
    Priority = 0x2,
    RstStream = 0x3,
    Settings = 0x4,
    PushPromise = 0x5,
    Ping = 0x6,
    Goaway = 0x7,
    WindowUpdate = 0x8,
    Continuation = 0x9,
};

/// The error codes of RST_STREAM and GOAWAY (RFC 9113, section 7).
enum class ErrorCode : std::uint32_t {
    NoError = 0x0,
    ProtocolError = 0x1,
    InternalError = 0x2,
    FlowControlError = 0x3,
    SettingsTimeout = 0x4,
    StreamClosed = 0x5,
    FrameSizeError = 0x6,
    RefusedStream = 0x7,
    Cancel = 0x8,
    CompressionError = 0x9,
    ConnectError = 0xa,
    EnhanceYourCalm = 0xb,
    InadequateSecurity = 0xc,
    Http11Required = 0xd,
};

[[nodiscard]] std::string_view to_string(ErrorCode code) noexcept;

/// Streams a client may have open at once (SETTINGS_MAX_CONCURRENT_STREAMS).
/// Each holds a request and its response, so this bounds a connection's
/// memory.
inline constexpr std::uint32_t max_concurrent_streams = 100;

/// The largest frame payload either side sends: the protocol's default,
/// which this server doesn't raise.
inline constexpr std::size_t max_frame_size = 16384;

/// The receive window this server keeps open for the connection, and for
/// the one stream at a time whose request body may use more than the
/// default 64 KiB: how much a client may send before the server has read
/// it. See Session for why only one.
inline constexpr std::uint32_t receive_window = 1U << 20U;

/// The server side of one HTTP/2 connection, without the I/O: bytes from
/// the client go in through receive(), bytes for the client come out of
/// take_output(). The caller (an event loop) moves them between the session
/// and the socket, and keeps the time.
///
/// Requests are routed as soon as they have fully arrived, inside
/// receive(), and their responses are sent as flow control allows:
/// take_output() interleaves the streams' DATA frames, a frame each in
/// turn, and pulls streamed bodies only as fast as the client accepts them.
///
/// Protocol errors are handled as RFC 9113 says: one that affects a stream
/// resets that stream (RST_STREAM), and one that affects the connection
/// sends GOAWAY, after which finished() is true. A request that is
/// well-formed HTTP/2 but unacceptable here (too large, an unknown
/// method, a bad path) gets the same status code as over HTTP/1.1.
///
/// Request bodies are buffered whole, as over HTTP/1.1, so their memory is
/// bounded by flow control. Only the oldest stream still receiving a body
/// (the "uploader") has its window opened as it reads, up to
/// max_body_bytes; the others keep the default 64 KiB window until their
/// turn. One connection then holds at most one full body plus 64 KiB per
/// other stream, and the upload in progress can always finish: bodies
/// sharing one window could fill it between them before any completed.
///
/// Not thread-safe: one connection, one thread.
class Session {
public:
    using Clock = std::chrono::steady_clock;

    /// Uses `config` for limits, timeouts, the access log and errors, and
    /// `router` for requests; both must outlive the session. Queues the
    /// server's SETTINGS, which take_output() sends first.
    Session(const ServerConfig& config, const Router& router);
    ~Session();

    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    Session(Session&&) = delete;
    Session& operator=(Session&&) = delete;

    /// Feeds bytes received from the client, starting with the client
    /// preface, in any pieces. Handles every frame that is complete, and
    /// routes every request that is. Ignored once finished().
    void receive(std::string_view bytes);

    /// Bytes to send, about `limit` of them at most (a frame may run over):
    /// queued frames first, then response headers, then DATA frames, as
    /// far as the flow-control windows allow. May run body streams.
    [[nodiscard]] std::string take_output(std::size_t limit = std::size_t{64} * 1024);

    /// Whether take_output() has something to send now. False when every
    /// response is waiting for the client to open its window.
    [[nodiscard]] bool wants_to_write() const noexcept;

    /// Whether the connection is done: after a GOAWAY for an error, or
    /// after shutdown() (or the client's GOAWAY) once every stream has
    /// finished. Close it once take_output() has nothing more.
    [[nodiscard]] bool finished() const noexcept;

    /// Whether no request is in progress: no open streams, and no header
    /// block half-received. An idle connection may be closed after the
    /// idle timeout.
    [[nodiscard]] bool idle() const noexcept;

    /// Stops gracefully: sends GOAWAY naming the last stream this session
    /// will serve, and finishes the streams already open.
    void shutdown();

    /// When the connection last made progress: a stream opened or closed,
    /// or response bytes went out (or the session started). Idle and
    /// stalled connections time out from here, so that frames which don't
    /// move a request along (PING, SETTINGS, WINDOW_UPDATE) can't keep a
    /// connection open forever.
    [[nodiscard]] Clock::time_point last_progress() const noexcept { return progress_; }

    /// When the oldest request still arriving runs out of time
    /// (Timeouts::request); nothing if no request is arriving.
    [[nodiscard]] std::optional<Clock::time_point> next_deadline() const;

    /// Answers 408 to each request whose time ran out by `now`.
    void expire(Clock::time_point now);

    /// For tests: the client's stream IDs that are open.
    [[nodiscard]] std::size_t open_streams() const noexcept { return streams_.size(); }

    /// For tests: how many reset streams are remembered.
    [[nodiscard]] std::size_t resets_remembered() const noexcept { return reset_streams_.size(); }

private:
    struct Stream;
    class ConnectionError;
    struct PseudoHeaders;

    // ---- Receiving ----
    void process_frames();
    void handle_frame(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                      std::string_view payload);
    void on_data(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload);
    void on_headers(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload);
    void on_continuation(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload);
    void on_priority(std::uint32_t stream_id, std::string_view payload);
    void on_rst_stream(std::uint32_t stream_id, std::string_view payload);
    void on_settings(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload);
    void on_ping(std::uint8_t flags, std::uint32_t stream_id, std::string_view payload);
    void on_goaway(std::uint32_t stream_id, std::string_view payload);
    void on_window_update(std::uint32_t stream_id, std::string_view payload);
    /// A complete header block: decodes it, and starts or ends a request.
    void header_block_done();
    void request_headers(Stream& stream, std::vector<HeaderField> fields);
    /// Sorts a request's fields into `pseudo` and its headers; false if
    /// they are malformed, after resetting the stream.
    bool take_request_fields(Stream& stream, std::vector<HeaderField>& fields,
                             PseudoHeaders& pseudo);
    /// Sets the request's path and query from `:path`; false after
    /// answering 400 if it is unusable.
    bool take_request_path(Stream& stream, const std::string& path);
    void request_trailers(Stream& stream, std::vector<HeaderField> fields);
    /// The client has sent the whole request: routes it.
    void request_complete(Stream& stream);
    /// Sends 100 Continue if the request asks for it with
    /// "Expect: 100-continue" and has a body to come.
    void send_continue(Stream& stream);
    /// A padded DATA frame's payload without its padding.
    static std::string_view strip_padding(std::string_view payload);
    /// Adds DATA to `stream`'s request body, or answers 413 if it is too
    /// large. `length` is the whole frame's, as flow control counts it.
    void append_body(Stream& stream, std::string_view data, std::size_t length, bool end_stream);
    /// Returns DATA's bytes to the connection's receive window.
    void consume_connection_window(std::size_t length);
    /// Makes the oldest stream still receiving a body the uploader, if
    /// there is none, and opens its window.
    void promote_uploader();

    // ---- Sending ----
    void respond(Stream& stream, Response response);
    void send_headers(Stream& stream);
    /// Sends the next DATA frame of `stream`, if it has one and the windows
    /// allow. Returns whether it sent anything.
    bool send_data(Stream& stream, std::size_t budget);
    /// Ends `stream` after its response's last frame.
    void finish(Stream& stream);
    void reset(std::uint32_t stream_id, ErrorCode code);
    void fail(ErrorCode code, std::string_view reason);
    void write_frame(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                     std::string_view payload);
    void close_stream(std::uint32_t stream_id);
    [[nodiscard]] bool recently_reset(std::uint32_t stream_id) const noexcept;
    /// Whether `stream_id` is a stream the client opened after this side's
    /// GOAWAY, whose frames are ignored.
    [[nodiscard]] bool ignored_after_goaway(std::uint32_t stream_id) const noexcept;
    /// Whether `stream`'s request is on the clock (Timeouts::request).
    [[nodiscard]] bool request_timed(const Stream& stream) const noexcept;
    /// Whether `stream_id` names a stream that was never opened: one the
    /// client hasn't reached yet, or one of the server's (even) IDs.
    [[nodiscard]] bool is_idle(std::uint32_t stream_id) const noexcept;

    const ServerConfig& config_;
    const Router& router_;
    hpack::Decoder decoder_;
    hpack::Encoder encoder_;

    std::string input_;
    std::string output_; ///< Frames queued, ahead of responses.
    bool preface_received_ = false;
    bool settings_received_ = false;
    bool goaway_sent_ = false;
    bool failed_ = false;

    std::map<std::uint32_t, std::unique_ptr<Stream>> streams_;
    /// The highest stream ID the client has opened; lower ones it doesn't
    /// have open are closed.
    std::uint32_t last_stream_id_ = 0;
    /// The last stream ID this side's GOAWAY named, once sent.
    std::uint32_t goaway_last_stream_ = 0;
    /// Streams this side reset, recently: frames the client sent before it
    /// saw the reset are ignored rather than answered.
    std::deque<std::uint32_t> reset_streams_;
    /// Streams the client reset before their response finished, and
    /// streams it opened; together they detect a "rapid reset" flood.
    std::size_t client_resets_ = 0;
    std::size_t streams_opened_ = 0;

    /// A header block arriving in HEADERS and CONTINUATION frames.
    std::uint32_t header_stream_ = 0; ///< 0 if none.
    std::uint8_t header_flags_ = 0;
    /// The HEADERS frame made its stream depend on itself.
    bool header_self_dependent_ = false;
    std::string header_block_;

    // Flow control. Send windows can go negative when the client shrinks
    // SETTINGS_INITIAL_WINDOW_SIZE.
    std::int64_t send_window_ = 65535;
    std::int64_t peer_initial_window_ = 65535;
    std::size_t peer_max_frame_size_ = max_frame_size;
    std::int64_t receive_window_ = receive_window;
    std::size_t received_unacknowledged_ = 0;
    /// The stream whose body may use more than the default window; 0 if
    /// none.
    std::uint32_t uploader_ = 0;
    std::uint32_t next_to_send_ = 0;            ///< Round-robin position among streams.
    Clock::time_point progress_ = Clock::now(); ///< See last_progress().
};

} // namespace http::http2
