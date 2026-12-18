#pragma once

#include "http/config.hpp"
#include "http/listener.hpp"
#include "http/request_parser.hpp"
#include "http/router.hpp"
#include "http/socket.hpp"
#include "http/status.hpp"
#include "http/tls.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace http {

class ThreadPool;

namespace detail {
class CurrentTls;
class LingeringSockets;
} // namespace detail

/// One line of the access log: a request (or a rejected one) and its outcome.
struct AccessLogEntry {
    std::string_view method; ///< "-" if the request couldn't be parsed.
    std::string_view target; ///< "-" if the request couldn't be parsed.
    Status status;
    std::size_t bytes_sent;
    std::chrono::microseconds duration; ///< From the request's first byte to the response sent.
};

/// How long the server waits on a client before giving up on it.
struct Timeouts {
    /// Waiting for the first byte of a request on an open connection. On
    /// expiry the connection is closed silently. Idle connections are also
    /// closed early when other connections are waiting with no worker free.
    std::chrono::milliseconds idle{5000};
    /// From a request's first byte until it has fully arrived. On expiry the
    /// client gets 408. This bounds slow-drip ("slowloris") clients, which
    /// a per-read timeout alone would not.
    std::chrono::milliseconds request{10000};
    /// Waiting for the client to accept more response data.
    std::chrono::milliseconds write{10000};
};

/// How the server waits for and serves connections.
enum class IoModel {
    /// A thread pool with blocking sockets: each active connection occupies
    /// a worker. Simple, and handlers may block, but open connections beyond
    /// the thread count must wait (or are closed under load).
    Threads,
    /// kqueue/epoll event loops over non-blocking sockets, one thread each
    /// (ServerConfig::loops). An idle connection costs memory, not a thread,
    /// so many thousands can be open at once. Handlers run on the loop
    /// threads, so a handler that blocks stalls every connection on its loop.
    Events,
};

[[nodiscard]] std::string_view to_string(IoModel model) noexcept;

[[nodiscard]] inline std::size_t default_thread_count() noexcept {
    // Workers block on I/O, so use more threads than cores.
    return std::max<std::size_t>(4, std::size_t{2} * std::thread::hardware_concurrency());
}

[[nodiscard]] inline std::size_t default_loop_count() noexcept {
    // Loops never block, so one per core keeps every core busy.
    return std::max<std::size_t>(1, std::thread::hardware_concurrency());
}

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080; ///< 0 picks a free port; see Server::port().

    IoModel io = IoModel::Threads;

    /// IoModel::Threads: worker threads.
    std::size_t threads = default_thread_count();
    /// IoModel::Threads: accepted connections waiting for a free worker.
    /// When full, new connections get 503 with Retry-After instead of
    /// waiting indefinitely.
    std::size_t queue_capacity = 256;
    /// IoModel::Events: event loops, each on its own thread (at least one).
    /// Every loop accepts from the same listening socket.
    std::size_t loops = default_loop_count();
    /// IoModel::Events: open connections, across all loops. Beyond this, new
    /// connections get 503 with Retry-After. Each needs a file descriptor, so
    /// the process's descriptor limit (ulimit -n) must allow it.
    std::size_t max_connections = 10000;

    Timeouts timeouts{};
    /// Requests served on one connection before it is closed. Without a cap,
    /// a few keep-alive clients could hold every worker indefinitely.
    /// HTTP/1.x only: an HTTP/2 connection serves its streams side by side,
    /// and is meant to stay open.
    std::size_t max_requests_per_connection = 100;
    /// IoModel::Events: serve HTTP/2 to clients that ask for it, over TLS
    /// through ALPN ("h2"), and over plain TCP to clients that start with
    /// the HTTP/2 connection preface ("h2c" with prior knowledge). The
    /// thread pool serves HTTP/1.1 only. On by default where HTTP/2 is built
    /// in (http2_available); in a build without it, true is refused.
    bool http2 = http2_available;
    ParserLimits parser_limits{};

    /// Serve HTTPS with this certificate and key; null for plain HTTP. See
    /// make_tls_context(), and Server::set_tls() to replace it while the
    /// server runs. With TLS, connections the server has no room for are
    /// closed rather than answered with 503, which they couldn't read
    /// before a TLS handshake.
    std::shared_ptr<const TlsContext> tls;

    /// Called once per response, from worker or loop threads; must be thread-safe.
    std::function<void(const AccessLogEntry&)> on_access;
    /// Called for unexpected errors, from any server thread; must be thread-safe.
    std::function<void(std::string_view)> on_error;
};

/// An HTTP/1.1 server with keep-alive, pipelining and the timeouts in
/// ServerConfig. ServerConfig::io chooses how connections are served: by a
/// thread pool, or by event loops. Either way the Router is shared by several
/// threads, so handlers must be safe to call concurrently.
class Server {
public:
    /// Binds the listening socket immediately, so port() is valid and bind
    /// errors surface here. Throws std::system_error on failure.
    Server(ServerConfig config, Router router);

    ~Server();

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(Server&&) = delete;

    /// Accepts and serves connections until stop() is called. Returns once
    /// every connection has finished, with the listening socket closed, so
    /// later connection attempts are refused. Call at most once.
    void run();

    /// Makes run() stop accepting and return once every connection is done.
    ///
    /// A graceful stop: a request in progress, including one still arriving,
    /// is finished (within the request and write timeouts) and answered with
    /// "Connection: close". Idle keep-alive connections are closed within
    /// about 50 ms.
    ///
    /// Safe to call from any thread, before or during run(), and from a
    /// signal handler: it only stores to a lock-free atomic and calls send()
    /// (once per event loop).
    void stop() noexcept;

    [[nodiscard]] std::uint16_t port() const noexcept { return listener_.port(); }

    /// Replaces the TLS certificate and settings, for instance with a renewed
    /// certificate, without a restart. Connections accepted from now on use
    /// `tls`; those already open keep the one they started with until they
    /// close. Safe to call from any thread, before or during run(), but not
    /// from a signal handler (it takes a lock).
    ///
    /// Throws std::invalid_argument if `tls` is null, and std::logic_error
    /// if the server was created without TLS: a plain HTTP server can't be
    /// turned into an HTTPS one.
    void set_tls(std::shared_ptr<const TlsContext> tls);

    /// The TLS context new connections use; null for plain HTTP.
    [[nodiscard]] std::shared_ptr<const TlsContext> tls() const;

private:
    void run_threads();
    void run_events();
    /// Returns false if accepting ran out of descriptors or memory, and
    /// should pause.
    [[nodiscard]] bool accept_connections(ThreadPool& pool, detail::LingeringSockets& rejected);
    [[nodiscard]] Socket reject(Socket socket) const;
    void report_error(std::string_view message) const;

    ServerConfig config_; // Its `tls` is moved into tls_.
    Router router_;
    Listener listener_;
    /// Null for plain HTTP.
    std::unique_ptr<detail::CurrentTls> tls_;

    // Connected socket pairs for the self-pipe trick: stop() writes a byte
    // to each `write` end, which wakes the poll() (or Poller) on the `read`
    // end. One per event loop, since each loop drains its own, plus one for
    // the acceptor thread where there is one; the thread pool model uses
    // the first. Created in the constructor, so stop() never allocates.
    struct WakeChannel {
        Socket read;
        Socket write;
    };

    std::vector<WakeChannel> wake_;
    std::atomic<bool> stopping_{false};

    static_assert(std::atomic<bool>::is_always_lock_free, "stop() must be async-signal-safe");
};

} // namespace http
