#pragma once

// Private to the library: the IoModel::Events implementation of http::Server.

#include "connection.hpp" // ResponseWriter
#include "http/config.hpp"
#include "http/listener.hpp"
#include "http/poller.hpp"
#include "http/request.hpp"
#include "http/response.hpp"
#include "http/router.hpp"
#include "http/server.hpp"
#include "http/socket.hpp"
#include "http/status.hpp"
#include "http/task.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#if HTTP_ENABLE_HTTP2
namespace http::http2 {
class Session;
} // namespace http::http2
#endif

namespace http::detail {

class CurrentTls;

/// The bytes written to an event loop's wake-up socket: Server::stop()
/// writes wake_stop; Inbox::push() writes wake_handover.
inline constexpr char wake_stop = 0;
inline constexpr char wake_handover = 1;

/// Whether `loops` event loops should get their connections from an
/// Acceptor rather than each accepting from the shared listener. Only where
/// the Poller would wake every loop for each new connection (kqueue), and
/// only with more than one loop.
[[nodiscard]] constexpr bool uses_acceptor(std::size_t loops) noexcept {
    return !Poller::shared_wakes_one && loops > 1;
}

/// A connection accepted by the Acceptor, on its way to an event loop. It
/// is already counted in the server's open connections.
struct Handover {
    Socket socket;
    /// Over ServerConfig::max_connections: answer 503 rather than serve it.
    bool over_limit = false;
};

/// The connections handed to one event loop, from the Acceptor's thread to
/// the loop's. Thread-safe.
class Inbox {
public:
    /// `wake` is the write end of the loop's wake-up socket.
    explicit Inbox(const Socket& wake) noexcept
        : wake_{wake} {}

    /// Adds a connection, and wakes the loop unless an earlier push has
    /// already done so and the loop hasn't taken it yet: so at most one
    /// wake_handover byte is ever waiting, and the socket's buffer can't
    /// fill up and block Server::stop().
    void push(Handover handover);

    /// Takes every connection pushed so far. For the loop.
    [[nodiscard]] std::vector<Handover> take();

private:
    const Socket& wake_;
    std::mutex mutex_;
    std::vector<Handover> pending_;
    bool woken_ = false;
};

/// Where kqueue would wake every event loop for each new connection, a
/// thread of its own accepts all of them instead, and deals them out to the
/// loops in turn through their Inboxes. It does nothing else, so a loop
/// busy in a slow handler can't hold up accepting.
class Acceptor {
public:
    /// `listener` must already be non-blocking. `wake` is the read end of
    /// the Acceptor's own wake-up socket, for Server::stop().
    Acceptor(Listener& listener, Socket& wake, std::span<const std::unique_ptr<Inbox>> inboxes,
             std::atomic<std::size_t>& open_connections, const ServerConfig& config);

    /// Accepts until the server is stopped.
    void run();

private:
    using Clock = std::chrono::steady_clock;

    /// Returns false if accepting ran out of descriptors or memory, and
    /// should pause.
    [[nodiscard]] bool accept_connections();

    Listener& listener_;
    Socket& wake_;
    std::span<const std::unique_ptr<Inbox>> inboxes_;
    std::atomic<std::size_t>& open_connections_;
    const ServerConfig& config_;
    std::size_t next_ = 0; ///< The loop to give the next connection to.
};

/// A single-threaded reactor that serves each connection with a coroutine.
/// Server runs one per ServerConfig::loops, each on its own thread; they
/// share nothing but the listener (or the Acceptor), the connection count
/// and the Router.
///
/// One Poller watches the listener, the loop's wake-up socket and every
/// connection the loop serves. A connection stays on the loop that took it. Each connection runs a
/// coroutine, serve(), which reads like blocking code (read a request, handle it, send the
/// response, repeat). Where blocking code would wait, the coroutine awaits wait(): it suspends, and
/// the loop resumes it when the socket is ready or its deadline passes.
///
/// So the connection logic is written once, top to bottom, while the loop
/// stays in charge of all waiting: one thread, any number of connections.
class EventLoop {
public:
    /// The loop takes its connections from one of two places. Either it
    /// accepts them from `listener`, which other loops on other threads may
    /// share and which must already be non-blocking, and `inbox` is null;
    /// or an Acceptor hands them over through `inbox`, and `listener` is
    /// null. `wake` is the read end of the loop's wake-up socket.
    /// `open_connections` counts connections across all loops, for
    /// ServerConfig::max_connections. `tls` gives new connections their TLS
    /// context; null for plain HTTP.
    EventLoop(Listener* listener, Inbox* inbox, Socket& wake, const std::atomic<bool>& stopping,
              std::atomic<std::size_t>& open_connections, const ServerConfig& config,
              const Router& router, const CurrentTls* tls);
    ~EventLoop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;
    EventLoop(EventLoop&&) = delete;
    EventLoop& operator=(EventLoop&&) = delete;

    /// Serves until the server is stopped and every connection has closed.
    void run();

private:
    using Clock = std::chrono::steady_clock;
    struct Connection;

    /// The connection should close without a response.
    struct Close {};

    /// The client speaks HTTP/2: through ALPN, or by starting with the
    /// HTTP/2 connection preface.
    struct SwitchToHttp2 {};

    /// What reading the next request produced: a request, an error status to
    /// answer with before closing, a reason to close silently, or HTTP/2.
    using ReadResult = std::variant<Request, Status, Close, SwitchToHttp2>;

    /// Suspends a connection's coroutine until its socket is ready for
    /// `interest` or `deadline` passes. `co_await` yields true if the socket
    /// is ready, false on timeout.
    struct Wait {
        EventLoop& loop;
        Connection& connection;
        Interest interest = Interest::Read;
        Clock::time_point deadline;

        // NOLINTNEXTLINE(readability-convert-member-functions-to-static): coroutine protocol
        [[nodiscard]] bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> waiter);
        [[nodiscard]] bool await_resume() const noexcept;
    };

    /// Suspends a connection's coroutine until the loop's next turn, so the
    /// stack unwinds and other connections get a turn. See serve().
    struct Yield {
        EventLoop& loop;
        Connection& connection;

        // NOLINTNEXTLINE(readability-convert-member-functions-to-static): coroutine protocol
        [[nodiscard]] bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> waiter);

        void await_resume() const noexcept {}
    };

    // ---- The loop ----
    void dispatch(const PollEvent& event);
    void accept_connections();
    /// Starts serving a connection that is already counted in
    /// open_connections_.
    void adopt(Socket socket, bool over_limit);
    /// Handles the wake-up socket: stop, a handover, or both.
    void wake_up();
    void begin_stop();
    /// Resumes the coroutine waiting on `connection`; closes the connection
    /// if the coroutine has finished.
    void resume(Connection& connection);
    /// Closes `connection` if its coroutine has finished, reporting any
    /// exception it failed with.
    void close_if_finished(Connection& connection);
    void expire_deadlines();
    /// Resumes the connections that yielded during this turn.
    void run_ready();
    [[nodiscard]] std::optional<std::chrono::milliseconds> time_until_next_deadline() const;
    void set_deadline(Connection& connection, Clock::time_point deadline);
    /// Destroys `connection` and its coroutine; the reference dangles afterwards.
    void close(Connection& connection) noexcept;

    // ---- A connection's coroutines ----
    [[nodiscard]] Wait wait(Connection& connection, Interest interest,
                            Clock::time_point deadline) noexcept;
    [[nodiscard]] Yield yield(Connection& connection) noexcept;
    Task<> serve(Connection& connection);
#if HTTP_ENABLE_HTTP2
    /// Serves an HTTP/2 connection through an http2::Session until it ends.
    Task<> serve_http2(Connection& connection);
    /// Writes everything `session` has to send; false if the client
    /// stopped reading or went away.
    Task<bool> write_http2(Connection& connection, http2::Session& session);
    /// Waits for the client to send more, and applies the session's
    /// timeouts if it doesn't; false if the connection should close.
    Task<bool> wait_http2(Connection& connection, http2::Session& session);
    /// Whether `connection`'s first bytes, or its TLS handshake, show that
    /// it speaks HTTP/2: yes, no, or nullopt while that can't be told yet.
    [[nodiscard]] static std::optional<bool> detect_http2(Connection& connection);
#endif
    Task<> reject(Connection& connection);
    Task<ReadResult> read_request(Connection& connection);
    /// Parses what has arrived: a switch to HTTP/2, a request or an error
    /// status, or nothing yet (after sending "100 Continue" if the client
    /// is waiting for it).
    Task<std::optional<ReadResult>> try_parse(Connection& connection);
    /// Sends everything `writer` produces and logs the response. Returns
    /// false if the connection failed or the body stream threw.
    Task<bool> send(Connection& connection, ResponseWriter writer, std::string method,
                    std::string target);
    /// Writes all of `bytes`, waiting while the socket is full, and adds
    /// what was written to `written`. Returns false if the connection
    /// failed or the client stopped reading.
    Task<bool> write(Connection& connection, std::span<const std::byte> bytes,
                     std::size_t& written);
    /// Sends FIN, then discards input until the client closes (see
    /// Connection::close_gracefully()).
    Task<> linger(Connection& connection);

    Listener* listener_;
    Inbox* inbox_;
    Socket& wake_;
    const std::atomic<bool>& stopping_;
    std::atomic<std::size_t>& open_connections_;
    const ServerConfig& config_;
    const Router& router_;
    const CurrentTls* tls_;

    Poller poller_;
    std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections_;
    /// The deadline of each waiting connection, soonest first.
    std::set<std::pair<Clock::time_point, std::uint64_t>> deadlines_;
    /// Connections that yielded, to resume on the next turn.
    std::vector<std::uint64_t> ready_;
    std::uint64_t next_token_;
    bool accepting_{true};
    /// While accept() is out of descriptors (is_out_of_resources), the
    /// listener isn't watched until then.
    std::optional<Clock::time_point> accept_paused_until_;
    std::vector<PollEvent> events_;
    std::array<std::byte, 16384> read_buffer_{}; ///< Shared: one coroutine runs at a time.
};

} // namespace http::detail
