#include "http/server.hpp"

#include "connection.hpp"
#include "current_tls.hpp"
#include "event_loop.hpp"
#include "http/response.hpp"
#include "http/thread_pool.hpp"
#include "last_error.hpp"
#include "narrow.hpp"

#include <sys/socket.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <exception>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <poll.h>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace http {

namespace {

using namespace std::chrono_literals;

/// Whether poll() reported `fd` as readable. pollfd's fields are signed, so
/// the flags are compared as unsigned.
[[nodiscard]] bool readable(const pollfd& fd) noexcept {
    return (static_cast<unsigned short>(fd.revents) & static_cast<unsigned short>(POLLIN)) != 0;
}

/// A job for the thread pool: one accepted connection.
///
/// A named type rather than a lambda, so that when the pool's queue is full
/// the server can take the socket back out and reject the connection.
struct ConnectionJob {
    Socket socket;
    const Router* router;
    const ServerConfig* config;
    const ThreadPool* pool;
    /// The TLS context when the connection was accepted; null for plain HTTP.
    std::shared_ptr<const TlsContext> tls;

    void operator()(const std::stop_token& stop) {
        try {
            detail::Connection{std::move(socket), *router, *config, *pool, tls.get()}.serve(stop);
        } catch (const std::exception& e) { // Only from creating the TLS session.
            detail::report_error(*config, "connection error", e.what());
        }
    }
};

} // namespace

namespace detail {

/// Connections the thread pool had no room for, after their 503 was sent.
///
/// Closing such a socket at once can make the kernel answer the client's
/// request with a reset, which destroys the 503 before the client reads it.
/// So, as for served connections, the server lingers: it discards what the
/// client sends until the client closes or a deadline passes. This happens
/// on the accept thread, inside its poll() loop, so it never blocks accepting.
class LingeringSockets {
public:
    /// Beyond this many, rejected sockets are closed at once: under a flood a
    /// reset is acceptable, unbounded memory is not.
    static constexpr std::size_t capacity = 1024;

    void add(Socket socket) {
        if (entries_.size() < capacity) {
            entries_.push_back(
                {.socket = std::move(socket), .deadline = Clock::now() + detail::linger_timeout});
        }
    }

    /// Appends a pollfd per socket, in the order service() expects.
    void append_pollfds(std::vector<pollfd>& fds) const {
        for (const Entry& entry : entries_) {
            fds.push_back({.fd = entry.socket.native_handle(), .events = POLLIN, .revents = 0});
        }
    }

    /// How long poll() may wait before the next deadline, in poll()'s terms.
    [[nodiscard]] int poll_timeout() const {
        if (entries_.empty()) {
            return -1; // Forever.
        }
        const auto earliest = std::ranges::min_element(entries_, {}, &Entry::deadline)->deadline;
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(earliest - Clock::now());
        return static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(ms.count(), 0, 60'000));
    }

    /// Drains the sockets poll() reported, and closes those that are done.
    /// `fds` are the pollfds from append_pollfds(), with poll()'s results.
    void service(std::span<const pollfd> fds) {
        const auto now = Clock::now();
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            Entry& entry = entries_[i];
            entry.done = now >= entry.deadline || (fds[i].revents != 0 && drain(entry));
        }
        std::erase_if(entries_, [](const Entry& entry) { return entry.done; });
    }

private:
    using Clock = std::chrono::steady_clock;

    struct Entry {
        Socket socket;
        Clock::time_point deadline;
        std::size_t drained = 0;
        bool done = false;
    };

    /// Reads what is available. Returns true once the client has closed, the
    /// connection failed, or too much was discarded.
    [[nodiscard]] bool drain(Entry& entry) {
        for (;;) {
            std::error_code ec;
            const std::size_t n = entry.socket.read_some(buffer_, ec);
            if (ec) {
                return ec != std::errc::operation_would_block;
            }
            if (n == 0) {
                return true;
            }
            entry.drained += n;
            if (entry.drained >= detail::linger_max_bytes) {
                return true;
            }
        }
    }

    std::vector<Entry> entries_;
    std::array<std::byte, 4096> buffer_{};
};

} // namespace detail

Server::Server(ServerConfig config, Router router)
    : config_{std::move(config)}
    , router_{std::move(router)}
    , listener_{config_.host, config_.port} {
    if (config_.http2 && !http2_available) {
        throw std::invalid_argument(
            "ServerConfig::http2: HTTP/2 isn't built in (HTTP_ENABLE_HTTP2=OFF)");
    }
    if (config_.tls) {
        tls_ = std::make_unique<detail::CurrentTls>(std::move(config_.tls));
        config_.tls = nullptr;
    }
    config_.loops = std::max<std::size_t>(config_.loops, 1);
    // With event loops, one per loop, and one more for an Acceptor.
    const std::size_t channels =
        config_.io == IoModel::Events
            ? config_.loops + (detail::uses_acceptor(config_.loops) ? 1 : 0)
            : 1;
    wake_.reserve(channels);
    for (std::size_t i = 0; i < channels; ++i) {
        std::array<int, 2> fds{};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds.data()) != 0) {
            throw std::system_error(detail::last_error(), "socketpair");
        }
        wake_.push_back(WakeChannel{.read = Socket{fds[0]}, .write = Socket{fds[1]}});
    }
}

Server::~Server() = default;

void Server::set_tls(std::shared_ptr<const TlsContext> tls) {
    if (!tls) {
        throw std::invalid_argument("Server::set_tls needs a TLS context");
    }
    if (!tls_) {
        throw std::logic_error("Server::set_tls: the server was created without TLS");
    }
    tls_->set(std::move(tls));
}

std::shared_ptr<const TlsContext> Server::tls() const {
    return tls_ ? tls_->get() : nullptr;
}

std::string_view to_string(IoModel model) noexcept {
    switch (model) {
    case IoModel::Threads:
        return "threads";
    case IoModel::Events:
        return "events";
    }
    return "?";
}

void Server::run() {
    switch (config_.io) {
    case IoModel::Threads:
        run_threads();
        break;
    case IoModel::Events:
        run_events();
        break;
    }
}

void Server::run_events() {
    // Non-blocking: where loops share the listener, those that lose the
    // race for a connection get EAGAIN rather than block; and any accepting
    // thread takes every waiting connection, up to a batch, then stops.
    listener_.set_non_blocking(true);
    std::atomic<std::size_t> open_connections{0};

    // Where kqueue would wake every loop for each new connection, an
    // Acceptor on a thread of its own accepts them all and hands them out
    // through the loops' inboxes; it uses the last wake-up channel.
    const std::size_t loops = config_.loops;
    const bool acceptor = detail::uses_acceptor(loops);
    std::vector<std::unique_ptr<detail::Inbox>> inboxes;
    if (acceptor) {
        inboxes.reserve(loops);
        for (std::size_t i = 0; i < loops; ++i) {
            inboxes.push_back(std::make_unique<detail::Inbox>(wake_[i].write));
        }
    }

    std::mutex failure_mutex;
    std::exception_ptr failure;
    const auto record_failure = [&] {
        // One thread failing stops the server; the first failure is
        // rethrown from run() once every thread has finished.
        {
            const std::scoped_lock lock{failure_mutex};
            if (!failure) {
                failure = std::current_exception();
            }
        }
        stop();
    };
    const auto run_loop = [&](std::size_t index) {
        try {
            detail::EventLoop{acceptor ? nullptr : &listener_,
                              acceptor ? inboxes[index].get() : nullptr,
                              wake_[index].read,
                              stopping_,
                              open_connections,
                              config_,
                              router_,
                              tls_.get()}
                .run();
        } catch (...) {
            record_failure();
        }
    };
    const auto run_acceptor = [&] {
        try {
            detail::Acceptor{listener_, wake_[loops].read, inboxes, open_connections, config_}
                .run();
        } catch (...) {
            record_failure();
        }
    };

    {
        // Loop 0 runs on the calling thread; the other loops, and the
        // Acceptor if there is one, on their own threads.
        std::vector<std::jthread> threads;
        threads.reserve(wake_.size() - 1);
        try {
            for (std::size_t i = 1; i < loops; ++i) {
                threads.emplace_back(run_loop, i);
            }
            if (acceptor) {
                threads.emplace_back(run_acceptor);
            }
        } catch (...) {
            stop(); // So the threads already started finish and can be joined.
            throw;
        }
        run_loop(0);
    } // Joins the other threads.
    // As in run_threads(): don't leave clients waiting in the backlog. Only
    // once every thread has finished, since they all may use the listener.
    // Connections still in an inbox close as `inboxes` goes.
    listener_.close();

    if (failure) {
        std::rethrow_exception(failure);
    }
}

void Server::run_threads() {
    // Non-blocking, so the accept thread can take every waiting connection
    // per wake-up and stop when there are none.
    listener_.set_non_blocking(true);
    ThreadPool pool{config_.threads, config_.queue_capacity};
    detail::LingeringSockets rejected;
    std::vector<pollfd> fds;
    using Clock = std::chrono::steady_clock;
    // While out of descriptors, the listener isn't watched until then.
    std::optional<Clock::time_point> paused_until;

    while (!stopping_.load()) {
        if (paused_until && Clock::now() >= *paused_until) {
            paused_until.reset();
        }
        fds.clear();
        const short listen_events = paused_until ? 0 : POLLIN;
        fds.push_back({.fd = listener_.native_handle(), .events = listen_events, .revents = 0});
        fds.push_back({.fd = wake_.front().read.native_handle(), .events = POLLIN, .revents = 0});
        rejected.append_pollfds(fds);

        int timeout = rejected.poll_timeout();
        if (paused_until) {
            const auto ms =
                std::chrono::ceil<std::chrono::milliseconds>(*paused_until - Clock::now());
            const int resume_in =
                static_cast<int>(std::max<std::chrono::milliseconds::rep>(ms.count(), 0));
            timeout = timeout < 0 ? resume_in : std::min(timeout, resume_in);
        }
        if (::poll(fds.data(), detail::narrow<nfds_t>(fds.size()), timeout) < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::system_error(detail::last_error(), "poll");
        }
        if (fds[1].revents != 0) {
            break; // stop() was called.
        }
        rejected.service(std::span{fds}.subspan(2));
        if (!paused_until && readable(fds[0]) && !accept_connections(pool, rejected)) {
            paused_until = Clock::now() + detail::accept_backoff;
        }
    }
    // Refuse new clients while the connections in progress finish, rather
    // than leave them waiting in the backlog for an accept that never comes.
    listener_.close();
    // Destroying the pool requests stop on every connection and waits for
    // them to finish.
}

void Server::stop() noexcept {
    stopping_.store(true);
    // send() is async-signal-safe, and iterating the vector doesn't
    // allocate. If a wake-up byte can't be written, that socket's buffer is
    // full of earlier ones (an Inbox adds at most one of its own), so its
    // loop will wake, and stop, anyway.
    for (const WakeChannel& channel : wake_) {
        static_cast<void>(
            ::send(channel.write.native_handle(), &detail::wake_stop, 1, MSG_NOSIGNAL));
    }
}

// Accepts the connections waiting in the listen backlog, up to a batch.
//
// The backlog is small (macOS caps it at kern.ipc.somaxconn, 128 by
// default), and when it is full the kernel resets new connections. Taking
// one connection per poll() wake-up couldn't keep up with a burst of
// connections once rejecting them took time.
bool Server::accept_connections(ThreadPool& pool, detail::LingeringSockets& rejected) {
    constexpr int max_accepts = 64;
    for (int i = 0; i < max_accepts; ++i) {
        std::error_code ec;
        Socket client = listener_.accept(ec);
        if (ec) {
            // EAGAIN: no more waiting. ECONNABORTED: routine. Anything else
            // (e.g. EMFILE, out of descriptors) is worth knowing about.
            if (ec != std::errc::operation_would_block &&
                ec != std::errc::resource_unavailable_try_again &&
                ec != std::errc::connection_aborted) {
                report_error(std::format("accept failed: {}", ec.message()));
            }
            return !detail::is_out_of_resources(ec);
        }
        try {
            // Accepted sockets may inherit O_NONBLOCK from the listener (they
            // do on macOS); the workers use blocking I/O with timeouts.
            client.set_non_blocking(false);

            ConnectionJob job{.socket = std::move(client),
                              .router = &router_,
                              .config = &config_,
                              .pool = &pool,
                              .tls = tls_ ? tls_->get() : nullptr};
            if (!pool.try_submit(std::move(job))) {
                // try_submit only moves from job on success, so the socket is still here.
                if (tls_) {
                    // A TLS client couldn't read a 503 sent before the handshake.
                    detail::log_access(config_, "-", "-", Status::ServiceUnavailable, 0, {});
                    continue; // Closed here.
                }
                rejected.add(reject(std::move(job.socket))); // NOLINT(bugprone-use-after-move)
            }
        } catch (const std::exception& e) {
            // Setting up one connection failed: drop it (its socket closes
            // here), and keep accepting.
            report_error(std::format("connection error: {}", e.what()));
        }
    }
    return true;
}

// Answers 503 when every worker is busy and the queue is full, and returns
// the socket to linger on. Done on the accept thread, so it must not block:
// the socket is non-blocking, and the response is small enough to fit in the
// new socket's empty send buffer.
Socket Server::reject(Socket socket) const {
    try {
        socket.set_non_blocking(true);
        const std::string data = detail::service_unavailable_response();
        std::error_code ec;
        static_cast<void>(socket.write_some(std::as_bytes(std::span{data}), ec));
        socket.shutdown(ShutdownMode::Write);
    } catch (const std::exception& e) {
        report_error(std::format("rejecting connection failed: {}", e.what()));
    }
    detail::log_access(config_, "-", "-", Status::ServiceUnavailable, 0, {});
    return socket;
}

void Server::report_error(std::string_view message) const {
    detail::report_error(config_, message);
}

} // namespace http
