#include "event_loop.hpp"

#include "connection.hpp"
#include "current_tls.hpp"
#include "http/config.hpp"
#if HTTP_ENABLE_HTTP2
#include "http/http2.hpp"
#endif
#include "http/request_parser.hpp"

#include <sys/socket.h>

#include <algorithm>
#include <exception>
#include <format>
#include <span>
#include <system_error>
#include <utility>

namespace http::detail {

namespace {

using namespace std::chrono_literals;

constexpr std::uint64_t listener_token = 0;
constexpr std::uint64_t wake_token = 1;
constexpr std::uint64_t first_connection_token = 2;

/// Events handled per wait, and connections accepted per readiness event,
/// so that a flood of new connections can't starve existing ones.
constexpr std::size_t max_events = 256;
constexpr int max_accepts_per_event = 64;

/// When the server stops, an idle connection gets this long for a request
/// that may already be on its way (e.g. a client that just connected).
constexpr std::chrono::milliseconds idle_grace_on_stop = 50ms;

/// Connections beyond max_connections that may be answering 503 at once.
constexpr std::size_t max_rejecting = 1024;

[[nodiscard]] bool would_block(const std::error_code& ec) noexcept {
    return ec == std::errc::operation_would_block ||
           ec == std::errc::resource_unavailable_try_again;
}

/// What to do with a connection just accepted.
enum class Admission : std::uint8_t {
    Serve,
    Reject, ///< Over max_connections: answer 503.
    Drop,   ///< Beyond even the slack for 503s: close at once.
};

/// Decides what to do with a connection just accepted, from how many are
/// open, and counts it in `open_connections` unless it is dropped.
///
/// Beyond max_connections a connection is still taken on, briefly, to
/// answer 503 and linger. Beyond that slack too, it is closed at once:
/// under a flood a reset is acceptable, unbounded memory is not.
///
/// The count is shared by every thread that accepts. Loads and increments
/// race, so the limit can be overshot by at most one connection per
/// accepting thread.
[[nodiscard]] Admission admit(std::atomic<std::size_t>& open_connections,
                              const ServerConfig& config) {
    const std::size_t open = open_connections.load();
    const bool over_limit = open >= config.max_connections;
    if (over_limit && open >= config.max_connections + max_rejecting) {
        log_access(config, "-", "-", Status::ServiceUnavailable, 0, {});
        return Admission::Drop;
    }
    open_connections.fetch_add(1);
    return over_limit ? Admission::Reject : Admission::Serve;
}

/// What accept_one() found.
enum class Accepted : std::uint8_t {
    Connection,
    None,      ///< No more waiting, or an error reported.
    Exhausted, ///< Out of descriptors or memory: back off (is_out_of_resources).
};

/// Accepts one connection from `listener` into `socket`, reporting any
/// error worth knowing about.
[[nodiscard]] Accepted accept_one(Listener& listener, const ServerConfig& config, Socket& socket) {
    for (;;) {
        std::error_code ec;
        socket = listener.accept(ec);
        if (!ec) {
            return Accepted::Connection;
        }
        if (ec == std::errc::connection_aborted) {
            continue; // The client gave up while waiting: routine.
        }
        if (would_block(ec)) {
            return Accepted::None; // No more clients waiting is routine too.
        }
        report_error(config, "accept failed", ec.message());
        return is_out_of_resources(ec) ? Accepted::Exhausted : Accepted::None;
    }
}

} // namespace

// ---- Handing connections over -----------------------------------------------

void Inbox::push(Handover handover) {
    bool wake = false;
    {
        const std::scoped_lock lock{mutex_};
        pending_.push_back(std::move(handover));
        wake = !std::exchange(woken_, true);
    }
    if (wake) {
        // Never blocks: the loop's socket holds at most this byte and the
        // stop bytes. If it can't be written, the loop is going away.
        static_cast<void>(
            ::send(wake_.native_handle(), &wake_handover, 1, MSG_DONTWAIT | MSG_NOSIGNAL));
    }
}

std::vector<Handover> Inbox::take() {
    std::vector<Handover> taken;
    const std::scoped_lock lock{mutex_};
    taken.swap(pending_);
    // From here a push wakes the loop again.
    woken_ = false;
    return taken;
}

Acceptor::Acceptor(Listener& listener, Socket& wake,
                   std::span<const std::unique_ptr<Inbox>> inboxes,
                   std::atomic<std::size_t>& open_connections, const ServerConfig& config)
    : listener_{listener}
    , wake_{wake}
    , inboxes_{inboxes}
    , open_connections_{open_connections}
    , config_{config} {}

void Acceptor::run() {
    Poller poller;
    poller.add(listener_.native_handle(), Interest::Read, listener_token);
    poller.add(wake_.native_handle(), Interest::Read, wake_token);
    std::array<PollEvent, 2> events{};
    // While out of descriptors, the listener isn't watched until then.
    std::optional<Clock::time_point> paused_until;
    for (;;) {
        std::optional<std::chrono::milliseconds> timeout;
        if (paused_until) {
            timeout = std::max(
                std::chrono::ceil<std::chrono::milliseconds>(*paused_until - Clock::now()), 0ms);
        }
        const std::size_t count = poller.wait(events, timeout);
        const auto ready = std::span{events}.first(count);
        // Server::stop() is the only thing written to this wake-up socket.
        if (std::ranges::any_of(ready, [](const PollEvent& e) { return e.token == wake_token; })) {
            return;
        }
        if (paused_until) {
            if (Clock::now() >= *paused_until) {
                paused_until.reset();
                poller.add(listener_.native_handle(), Interest::Read, listener_token);
            }
            continue;
        }
        if (!ready.empty() && !accept_connections()) {
            poller.remove(listener_.native_handle());
            paused_until = Clock::now() + accept_backoff;
        }
    }
}

bool Acceptor::accept_connections() {
    for (int i = 0; i < max_accepts_per_event; ++i) {
        Socket socket;
        const Accepted accepted = accept_one(listener_, config_, socket);
        if (accepted != Accepted::Connection) {
            return accepted != Accepted::Exhausted;
        }
        const Admission admission = admit(open_connections_, config_);
        if (admission == Admission::Drop) {
            continue;
        }
        // In turn, so the loops get equal shares. A loop's load isn't taken
        // into account: it would take a shared count per loop, read on every
        // accept, and connections are short or limited in their requests.
        Inbox& inbox = *inboxes_[next_];
        next_ = (next_ + 1) % inboxes_.size();
        inbox.push({.socket = std::move(socket), .over_limit = admission == Admission::Reject});
    }
    return true;
}

struct EventLoop::Connection {
    Connection(std::uint64_t connection_token, Socket connection_socket, const ServerConfig& config,
               const TlsContext* tls)
        : token{connection_token}
        , transport{std::move(connection_socket), tls, config.http2}
        , parser{config.parser_limits}
        , detecting_http2{config.http2} {}

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;
    Connection(Connection&&) = delete;
    Connection& operator=(Connection&&) = delete;
    ~Connection() = default;

    std::uint64_t token;
    Transport transport;
    RequestParser parser;
    std::string input;
    Clock::time_point request_started_at;
    /// Until the first bytes (or the TLS handshake) show which protocol
    /// the client speaks.
    bool detecting_http2;

    // Set while the coroutine is suspended in wait().
    std::coroutine_handle<> waiter;
    Interest interest = Interest::Read;
    Clock::time_point deadline;
    bool timed_out = false;
    /// Waiting for the first byte of a request; closed early on stop.
    bool idle = false;
    /// Suspended in yield(): only run_ready() may resume it.
    bool yielded = false;
    /// How many times the loop has resumed the coroutine; lets serve() tell
    /// whether a request was handled without ever suspending.
    std::uint64_t resumes = 0;

    // Declared last, so it is destroyed first: the coroutine frame refers to
    // the members above.
    Task<> task;
};

// ---- Waiting ------------------------------------------------------------------

EventLoop::Wait EventLoop::wait(Connection& connection, Interest interest,
                                Clock::time_point deadline) noexcept {
    return Wait{
        .loop = *this, .connection = connection, .interest = interest, .deadline = deadline};
}

void EventLoop::Wait::await_suspend(std::coroutine_handle<> waiter) {
    // If this throws (the poller failed), the coroutine resumes with the
    // exception, as if the wait itself had thrown.
    if (connection.interest != interest) {
        loop.poller_.modify(connection.transport.socket().native_handle(), interest,
                            connection.token);
        connection.interest = interest;
    }
    loop.set_deadline(connection, deadline);
    connection.timed_out = false;
    connection.waiter = waiter;
}

bool EventLoop::Wait::await_resume() const noexcept {
    return !connection.timed_out;
}

EventLoop::Yield EventLoop::yield(Connection& connection) noexcept {
    return Yield{.loop = *this, .connection = connection};
}

void EventLoop::Yield::await_suspend(std::coroutine_handle<> waiter) {
    // No deadline while yielded: the connection runs again on the next turn.
    loop.deadlines_.erase({connection.deadline, connection.token});
    connection.yielded = true;
    connection.waiter = waiter;
    loop.ready_.push_back(connection.token);
}

// ---- The loop -----------------------------------------------------------------

EventLoop::EventLoop(Listener* listener, Inbox* inbox, Socket& wake,
                     const std::atomic<bool>& stopping, std::atomic<std::size_t>& open_connections,
                     const ServerConfig& config, const Router& router, const CurrentTls* tls)
    : listener_{listener}
    , inbox_{inbox}
    , wake_{wake}
    , stopping_{stopping}
    , open_connections_{open_connections}
    , config_{config}
    , router_{router}
    , tls_{tls}
    , next_token_{first_connection_token}
    , events_(max_events) {}

EventLoop::~EventLoop() = default;

void EventLoop::run() {
    wake_.set_non_blocking(true);
    if (listener_ != nullptr) {
        poller_.add_shared(listener_->native_handle(), listener_token);
    }
    poller_.add(wake_.native_handle(), Interest::Read, wake_token);

    while (accepting_ || !connections_.empty()) {
        // Connections that yielded are ready now, so don't sleep.
        auto timeout = ready_.empty() ? time_until_next_deadline() : 0ms;
        if (accept_paused_until_) {
            const auto resume_in = std::max(
                std::chrono::ceil<std::chrono::milliseconds>(*accept_paused_until_ - Clock::now()),
                0ms);
            timeout = timeout ? std::min(*timeout, resume_in) : resume_in;
        }
        const std::size_t count = poller_.wait(events_, timeout);
        for (const PollEvent& event : std::span{events_}.first(count)) {
            dispatch(event);
        }
        if (accept_paused_until_ && Clock::now() >= *accept_paused_until_) {
            accept_paused_until_.reset();
            if (accepting_) {
                poller_.add_shared(listener_->native_handle(), listener_token);
            }
        }
        expire_deadlines();
        run_ready();
    }
}

void EventLoop::dispatch(const PollEvent& event) {
    if (event.token == listener_token) {
        accept_connections();
        return;
    }
    if (event.token == wake_token) {
        wake_up();
        return;
    }
    // Not finding the connection is normal: an earlier event in the same
    // batch may have closed it.
    const auto it = connections_.find(event.token);
    if (it == connections_.end()) {
        return;
    }
    Connection& connection = *it->second;
    const bool wanted = event.hangup ||
                        (event.readable && has(connection.interest, Interest::Read)) ||
                        (event.writable && has(connection.interest, Interest::Write));
    if (connection.waiter && !connection.yielded && wanted) {
        resume(connection);
    }
}

void EventLoop::resume(Connection& connection) {
    ++connection.resumes;
    std::exchange(connection.waiter, {}).resume();
    close_if_finished(connection);
}

void EventLoop::close_if_finished(Connection& connection) {
    if (!connection.task.done()) {
        return; // Waiting again.
    }
    try {
        connection.task.result(); // Rethrows what the coroutine failed with.
    } catch (const std::exception& e) {
        report_error(config_, "connection error", e.what());
    } catch (...) {
        // As in the thread pool: one connection's failure, of whatever type,
        // mustn't escape run() and stop every connection on the loop.
        report_error(config_, "connection error", "unknown exception");
    }
    close(connection);
}

void EventLoop::accept_connections() {
    if (accept_paused_until_) {
        return; // An event from before the pause, in the same batch.
    }
    for (int i = 0; i < max_accepts_per_event && accepting_; ++i) {
        Socket socket;
        const Accepted accepted = accept_one(*listener_, config_, socket);
        if (accepted == Accepted::Exhausted) {
            // Stop watching the listener for a while (see is_out_of_resources).
            poller_.remove(listener_->native_handle());
            accept_paused_until_ = Clock::now() + accept_backoff;
        }
        if (accepted != Accepted::Connection) {
            return;
        }
        const Admission admission = admit(open_connections_, config_);
        if (admission != Admission::Drop) {
            adopt(std::move(socket), admission == Admission::Reject);
        }
    }
}

void EventLoop::adopt(Socket socket, bool over_limit) {
    const std::uint64_t token = next_token_++;
    Connection* connection = nullptr;
    try {
        socket.set_non_blocking(true);
        const std::shared_ptr<const TlsContext> tls = tls_ != nullptr ? tls_->get() : nullptr;
        auto owned = std::make_unique<Connection>(token, std::move(socket), config_, tls.get());
        // Lazy: the coroutine is created here, where failing to allocate it
        // drops one connection, and runs only once start() is called.
        owned->task = over_limit ? reject(*owned) : serve(*owned);
        connection = connections_.emplace(token, std::move(owned)).first->second.get();
        poller_.add(connection->transport.socket().native_handle(), Interest::Read, token);
    } catch (const std::exception& e) { // Creating the TLS session failed, for one.
        // Setting up one connection failed: drop it, and keep serving.
        connections_.erase(token);
        open_connections_.fetch_sub(1);
        report_error(config_, "connection error", e.what());
        return;
    }

    // Run the coroutine up to its first wait (or to its end).
    connection->task.start();
    close_if_finished(*connection);
}

void EventLoop::wake_up() {
    // Drain the wake-up bytes. With level-triggered events, leaving one
    // would wake the loop again at once.
    bool stop = false;
    std::error_code ec;
    for (;;) {
        const std::size_t n = wake_.read_some(read_buffer_, ec);
        if (ec || n == 0) {
            break;
        }
        const auto bytes = std::span{read_buffer_}.first(n);
        stop = stop || std::ranges::find(bytes, static_cast<std::byte>(wake_stop)) != bytes.end();
    }
    if (stop) {
        begin_stop();
    }
    if (inbox_ == nullptr) {
        return;
    }
    for (Handover& handover : inbox_->take()) {
        if (accepting_) {
            adopt(std::move(handover.socket), handover.over_limit);
        } else {
            // Stopping: closed unserved, like a client left in the backlog.
            open_connections_.fetch_sub(1);
        }
    }
}

void EventLoop::begin_stop() {
    if (!accepting_) {
        return;
    }
    accepting_ = false;
    if (listener_ != nullptr && !accept_paused_until_) { // Paused, it isn't watched.
        poller_.remove(listener_->native_handle());
    }

    // Requests in progress are finished; responses from now on say
    // "Connection: close". Idle connections get a short grace period in case
    // a request is already on its way; then their wait times out and they
    // close.
    const auto grace = Clock::now() + idle_grace_on_stop;
    for (const auto& [token, connection] : connections_) {
        if (connection->idle && connection->waiter && connection->deadline > grace) {
            set_deadline(*connection, grace);
        }
    }
}

void EventLoop::expire_deadlines() {
    const auto now = Clock::now();
    while (!deadlines_.empty() && deadlines_.begin()->first <= now) {
        const std::uint64_t token = deadlines_.begin()->second;
        deadlines_.erase(deadlines_.begin());
        Connection& connection = *connections_.at(token);
        if (connection.waiter && !connection.yielded) {
            connection.timed_out = true;
            resume(connection);
        }
    }
}

void EventLoop::run_ready() {
    // Swapped out first: a resumed coroutine may yield again, for the next turn.
    std::vector<std::uint64_t> ready;
    ready.swap(ready_);
    for (const std::uint64_t token : ready) {
        const auto it = connections_.find(token);
        if (it != connections_.end() && it->second->yielded) {
            it->second->yielded = false;
            resume(*it->second);
        }
    }
}

std::optional<std::chrono::milliseconds> EventLoop::time_until_next_deadline() const {
    if (deadlines_.empty()) {
        return std::nullopt; // Nothing to time out: sleep until an event.
    }
    const auto remaining = deadlines_.begin()->first - Clock::now();
    // Rounded up, so the loop doesn't wake just before a deadline and spin.
    return std::max(std::chrono::ceil<std::chrono::milliseconds>(remaining), 0ms);
}

void EventLoop::set_deadline(Connection& connection, Clock::time_point deadline) {
    deadlines_.erase({connection.deadline, connection.token});
    connection.deadline = deadline;
    deadlines_.emplace(deadline, connection.token);
}

void EventLoop::close(Connection& connection) noexcept {
    const std::uint64_t token = connection.token;
    deadlines_.erase({connection.deadline, token});
    poller_.remove(connection.transport.socket().native_handle());
    connections_.erase(token); // Destroys the coroutine, then closes the socket.
    open_connections_.fetch_sub(1);
}

// ---- A connection ---------------------------------------------------------------
//
// These coroutines mirror detail::Connection, the thread pool's blocking
// implementation: the same steps in the same order, with `co_await wait(...)`
// where that code blocks in read() or write() with a socket timeout.
//
// They take the Connection by reference, which the C++ Core Guidelines
// (CP.53) warn against: a coroutine can outlive what a reference refers to.
// Here it can't. Each Connection owns its coroutine (Connection::task,
// declared last so it is destroyed first), and the loop only destroys a
// Connection by erasing it, which destroys the coroutine first.
// NOLINTBEGIN(cppcoreguidelines-avoid-reference-coroutine-parameters)

Task<> EventLoop::serve(Connection& connection) {
    for (std::size_t served = 1;; ++served) {
        const std::uint64_t resumes_at_start = connection.resumes;
        ReadResult result = co_await read_request(connection);

        if (std::holds_alternative<Close>(result)) {
            co_return;
        }
#if HTTP_ENABLE_HTTP2
        if (std::holds_alternative<SwitchToHttp2>(result)) {
            co_await serve_http2(connection);
            co_return;
        }
#endif
        if (const Status* status = std::get_if<Status>(&result)) {
            if (co_await send(connection,
                              ResponseWriter{Response::error(*status), false, false,
                                             Version::Http11, config_},
                              "-", "-")) {
                co_await linger(connection);
            }
            co_return;
        }

        const Request& request = std::get<Request>(result);
        // Handlers run on the loop thread: a slow one delays every connection.
        Response response = router_.handle(request);
        // Decided after the handler ran, so a stop requested meanwhile is seen.
        ResponseWriter writer{std::move(response),
                              request.keep_alive() &&
                                  served < config_.max_requests_per_connection && !stopping_.load(),
                              request.method == Method::Head, request.version, config_};
        const bool keep_alive = writer.keep_alive();

        const bool sent = co_await send(connection, std::move(writer),
                                        std::string{to_string(request.method)}, request.target);
        if (!sent) {
            co_return;
        }
        if (!keep_alive) {
            co_await linger(connection);
            co_return;
        }

        // A request handled without ever suspending (e.g. one of many a
        // client pipelined) yields before the next one. That gives other
        // connections a turn, and it unwinds the stack: each child task
        // that finishes without suspending resumes its parent through
        // symmetric transfer, which only avoids stack growth when the
        // compiler emits a tail call. Clang always does; GCC not below -O2.
        if (connection.resumes == resumes_at_start) {
            co_await yield(connection);
        }
    }
}

// Answers 503 to a connection there is no room for. With TLS, closes it:
// the client couldn't read a 503 sent before the handshake, and doing the
// handshake is the work there's no room for.
Task<> EventLoop::reject(Connection& connection) {
    connection.request_started_at = Clock::now();
    if (connection.transport.is_tls()) {
        log_access(config_, "-", "-", Status::ServiceUnavailable, 0, {});
        co_return;
    }
    Response response = Response::error(Status::ServiceUnavailable);
    response.headers.set("Retry-After", "1");
    if (co_await send(connection,
                      ResponseWriter{std::move(response), false, false, Version::Http11, config_},
                      "-", "-")) {
        co_await linger(connection);
    }
}

Task<EventLoop::ReadResult> EventLoop::read_request(Connection& connection) {
    // Bytes left over from a pipelined request mean the next one has started.
    bool started = false;
    Clock::time_point deadline;
    const auto start_request = [&] { // Once per request.
        if (std::exchange(started, true)) {
            return;
        }
        connection.request_started_at = Clock::now();
        deadline = connection.request_started_at + config_.timeouts.request;
    };
    // Idle, a connection may wait up to the idle timeout; once a request has
    // started, all of it must arrive by its deadline, or the client gets 408.
    if (connection.input.empty()) {
        deadline = Clock::now() + config_.timeouts.idle;
    } else {
        start_request();
    }

    for (;;) {
        if (auto parsed = co_await try_parse(connection)) {
            co_return std::move(*parsed);
        }

        std::error_code ec;
        const std::size_t n = connection.transport.read_some(read_buffer_, ec);
        if (would_block(ec)) {
            // Part of a TLS record means a request has started, though none
            // of it can be decrypted yet.
            if (connection.transport.request_arriving()) {
                start_request();
            }
            connection.idle = !started;
            // Usually Read; with TLS, a handshake may need to write first.
            const bool ready = co_await wait(connection, connection.transport.wants(), deadline);
            connection.idle = false;
            if (!ready) {
                co_return started ? ReadResult{Status::RequestTimeout} : ReadResult{Close{}};
            }
            continue;
        }
        if (ec && !is_disconnect(ec)) {
            report_error(config_, "read failed", ec.message());
        }
        if (ec || n == 0) {
            co_return Close{}; // The client closed, or the connection failed.
        }

        start_request();
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        connection.input.append(reinterpret_cast<const char*>(read_buffer_.data()), n);
    }
}

#if HTTP_ENABLE_HTTP2
// ---- HTTP/2 (HTTP_ENABLE_HTTP2) ----

std::optional<bool> EventLoop::detect_http2(Connection& connection) {
    // Over TLS, ALPN decides, once the handshake is done.
    if (connection.transport.is_tls()) {
        if (!connection.transport.handshake_done()) {
            return std::nullopt;
        }
        return connection.transport.negotiated_http2();
    }
    // Over plain TCP, a client with prior knowledge starts with the HTTP/2
    // preface, which no HTTP/1.x request line can begin with: its method,
    // "PRI", is reserved for this.
    const std::string_view input = connection.input;
    const std::string_view preface = http2::client_preface;
    const std::size_t n = std::min(input.size(), preface.size());
    if (input.substr(0, n) != preface.substr(0, n)) {
        return false;
    }
    if (n < preface.size()) {
        return std::nullopt;
    }
    return true;
}

Task<> EventLoop::serve_http2(Connection& connection) {
    // The session does the protocol; this loop moves its bytes, and keeps
    // the time. Responses are written before more input is read, so a
    // client that sends without reading can't make output pile up: its
    // reads stall on the write timeout instead.
    http2::Session session{config_, router_};
    session.receive(connection.input);
    connection.input.clear();

    for (;;) {
        const auto resumes_at_start = connection.resumes;
        if (stopping_.load()) {
            session.shutdown(); // GOAWAY once; the open streams finish.
        }
        if (!co_await write_http2(connection, session)) {
            co_return; // The client stopped reading, or went away.
        }
        if (session.finished()) {
            co_await linger(connection);
            co_return;
        }

        std::error_code ec;
        const std::size_t n = connection.transport.read_some(read_buffer_, ec);
        if (would_block(ec)) {
            if (!co_await wait_http2(connection, session)) {
                co_return; // The client never opened its window.
            }
            continue;
        }
        if (ec && !is_disconnect(ec)) {
            report_error(config_, "read failed", ec.message());
        }
        if (ec || n == 0) {
            co_return;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
        session.receive({reinterpret_cast<const char*>(read_buffer_.data()), n});
        // A client whose input never runs dry, and whose responses never
        // fill the socket, would otherwise keep this loop to itself: give
        // the other connections a turn, as serve() does between requests.
        if (connection.resumes == resumes_at_start) {
            co_await yield(connection);
        }
    }
}

Task<bool> EventLoop::write_http2(Connection& connection, http2::Session& session) {
    while (session.wants_to_write()) {
        const std::string out = session.take_output();
        std::size_t written = 0;
        if (!co_await write(connection, std::as_bytes(std::span{out}), written)) {
            co_return false;
        }
    }
    co_return true;
}

Task<bool> EventLoop::wait_http2(Connection& connection, http2::Session& session) {
    // Idle, the connection may wait for the idle timeout; with a request
    // arriving, until its deadline; with responses held up by flow control,
    // for the client to open its window, as long as a write may take. The
    // idle and write timeouts run from the session's last progress, not
    // from now: a client sending only PINGs mustn't reset them.
    const bool idle = session.idle();
    const Clock::time_point since = session.last_progress();
    const std::optional<Clock::time_point> request_deadline = session.next_deadline();
    const Clock::time_point deadline =
        idle ? since + config_.timeouts.idle
             : request_deadline.value_or(since + config_.timeouts.write);

    connection.idle = idle;
    const bool ready = co_await wait(connection, connection.transport.wants(), deadline);
    connection.idle = false;
    if (ready) {
        co_return true;
    }
    if (idle) {
        session.shutdown(); // Idle too long: GOAWAY, then close.
        co_return true;
    }
    if (request_deadline && Clock::now() >= *request_deadline) {
        session.expire(Clock::now()); // 408 for the requests that ran out of time.
        co_return true;
    }
    co_return false;
}
#endif // HTTP_ENABLE_HTTP2

Task<std::optional<EventLoop::ReadResult>> EventLoop::try_parse(Connection& connection) {
#if HTTP_ENABLE_HTTP2
    if (connection.detecting_http2) {
        const std::optional<bool> http2 = detect_http2(connection);
        if (http2 == true) {
            co_return SwitchToHttp2{};
        }
        connection.detecting_http2 = !http2.has_value();
        if (connection.detecting_http2) {
            co_return std::nullopt; // Can't tell yet: read more.
        }
    }
#endif
    const ParseResult parsed = connection.parser.parse(connection.input);
    connection.input.erase(0, parsed.consumed);
    switch (parsed.status) {
    case ParseStatus::Complete:
        co_return connection.parser.take_request();
    case ParseStatus::Error:
        co_return status_for(connection.parser.error().value_or(ParseError::BadRequest));
    case ParseStatus::NeedMore:
        break;
    }
    if (connection.parser.take_continue()) {
        std::size_t ignored = 0;
        // A failure shows up as the read that follows failing.
        static_cast<void>(
            co_await write(connection, std::as_bytes(std::span{continue_response}), ignored));
    }
    co_return std::nullopt;
}

Task<bool> EventLoop::send(Connection& connection, ResponseWriter writer, std::string method,
                           std::string target) {
    // Most responses fit in the socket's send buffer and go out without
    // waiting. The write deadline restarts after any progress, like a
    // blocking socket's send timeout.
    std::size_t written = 0;
    bool ok = true;
    for (;;) {
        std::optional<std::string> data;
        try {
            data = writer.next();
        } catch (...) {
            report_stream_failure(config_, writer, connection.transport.socket());
            ok = false;
            break;
        }
        if (!data) {
            break;
        }
        if (!co_await write(connection, std::as_bytes(std::span{*data}), written)) {
            ok = false;
            break;
        }
    }

    log_access(config_, method, target, writer.status(), written,
               std::chrono::duration_cast<std::chrono::microseconds>(
                   Clock::now() - connection.request_started_at));
    co_return ok;
}

Task<bool> EventLoop::write(Connection& connection, std::span<const std::byte> bytes,
                            std::size_t& written) {
    std::size_t block_written = 0;
    while (block_written < bytes.size()) {
        std::error_code ec;
        // After would-block, a TLS write must be retried with the same
        // bytes, which this loop does.
        block_written += connection.transport.write_some(bytes.subspan(block_written), ec);
        if (!ec) {
            continue;
        }
        if (would_block(ec) && co_await wait(connection, connection.transport.wants(),
                                             Clock::now() + config_.timeouts.write)) {
            continue;
        }
        if (!would_block(ec) && !is_disconnect(ec)) {
            report_error(config_, "write failed", ec.message());
        }
        written += block_written;
        co_return false; // Failed, or the client stopped reading.
    }
    written += block_written;
    co_return true;
}

Task<> EventLoop::linger(Connection& connection) {
    // close_notify (with TLS) and FIN; then the input is discarded from the
    // socket, not decrypted.
    connection.transport.shutdown_write();
    const auto deadline = Clock::now() + linger_timeout;
    std::size_t drained = 0;
    while (drained < linger_max_bytes) {
        std::error_code ec;
        const std::size_t n = connection.transport.socket().read_some(read_buffer_, ec);
        if (would_block(ec)) {
            if (!co_await wait(connection, Interest::Read, deadline)) {
                co_return; // The client never closed its side.
            }
            continue;
        }
        if (ec || n == 0) {
            co_return; // Closed, or gone.
        }
        drained += n;
    }
}

// NOLINTEND(cppcoreguidelines-avoid-reference-coroutine-parameters)

} // namespace http::detail
