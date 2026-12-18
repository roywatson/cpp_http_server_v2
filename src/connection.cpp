#include "connection.hpp"

#include <algorithm>
#include <exception>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace http::detail {

namespace {

using namespace std::chrono_literals;

/// How often an idle connection checks whether other connections are waiting
/// for a worker.
constexpr std::chrono::milliseconds idle_poll_interval = 50ms;

/// Rounds up to whole milliseconds, never below 1: a zero socket timeout
/// would mean "wait forever".
[[nodiscard]] std::chrono::milliseconds at_least_1ms(std::chrono::steady_clock::duration d) {
    return std::max(std::chrono::ceil<std::chrono::milliseconds>(d), 1ms);
}

} // namespace

// EINVAL is included because macOS returns it from setsockopt() once the
// peer has reset the connection.
bool is_disconnect(const std::error_code& ec) noexcept {
    // A protocol error is a TLS handshake or record the client got wrong,
    // such as plain HTTP sent to the TLS port, or a scanner's probe.
    return ec == std::errc::broken_pipe || ec == std::errc::connection_reset ||
           ec == std::errc::timed_out || ec == std::errc::not_connected ||
           ec == std::errc::invalid_argument || ec == std::errc::protocol_error;
}

bool is_out_of_resources(const std::error_code& ec) noexcept {
    return ec == std::errc::too_many_files_open || ec == std::errc::too_many_files_open_in_system ||
           ec == std::errc::no_buffer_space || ec == std::errc::not_enough_memory;
}

ResponseWriter::ResponseWriter(Response response, bool keep_alive, bool head_only, Version version,
                               const ServerConfig& config)
    : response_{std::move(response)}
    , config_{&config}
    , keep_alive_{keep_alive}
    , head_only_{head_only} {
    if (response_.stream && allows_body(response_.status) && !response_.stream_size) {
        // HEAD gets the same framing headers that GET would, without a body.
        framing_ = version == Version::Http11 ? Framing::Chunked : Framing::CloseDelimited;
    }
    remaining_ = response_.stream_size.value_or(0);
    if (framing_ == Framing::CloseDelimited) {
        keep_alive_ = false;
    }
}

std::string ResponseWriter::encode_head() {
    response_.headers.set("Connection", keep_alive_ ? "keep-alive" : "close");
    try {
        return serialize_head(response_, framing_);
    } catch (const std::invalid_argument& e) {
        // A handler produced an invalid header. Answer 500 instead, keeping
        // the same Connection decision; the framing is still correct.
        report_error(*config_, "invalid response", e.what());
        response_ = Response::error(Status::InternalServerError);
        response_.headers.set("Connection", keep_alive_ ? "keep-alive" : "close");
        framing_ = Framing::ContentLength;
        return serialize_head(response_, framing_);
    }
}

std::optional<std::string> ResponseWriter::next() {
    if (done_) {
        return std::nullopt;
    }
    if (!head_sent_) {
        head_sent_ = true;
        std::string head = encode_head();
        if (head_only_ || !allows_body(response_.status) || !response_.stream) {
            done_ = true;
            if (!head_only_ && allows_body(response_.status)) {
                head += response_.body;
            }
        }
        return head;
    }
    for (;;) {
        std::optional<std::string> piece = response_.stream();
        if (!piece) {
            done_ = true;
            check_size(0, true);
            if (framing_ == Framing::Chunked) {
                return std::string{last_chunk};
            }
            return std::nullopt;
        }
        if (!piece->empty()) {
            check_size(piece->size(), false);
            return framing_ == Framing::Chunked ? encode_chunk(*piece) : std::move(*piece);
        }
    }
}

void ResponseWriter::check_size(std::size_t piece, bool ended) {
    if (!response_.stream_size) {
        return;
    }
    // The Content-Length is already out, so a body of another size can't
    // be sent correctly: the caller abandons the connection.
    if (piece > remaining_) {
        throw std::length_error(std::format("body stream produced more than the {} bytes declared",
                                            *response_.stream_size));
    }
    remaining_ -= piece;
    if (ended && remaining_ > 0) {
        throw std::length_error(std::format("body stream ended {} bytes short of the {} declared",
                                            remaining_, *response_.stream_size));
    }
}

void report_stream_failure(const ServerConfig& config, const ResponseWriter& writer,
                           Socket& socket) noexcept {
    try {
        throw;
    } catch (const std::exception& e) {
        report_error(config, "response body stream failed", e.what());
    } catch (...) {
        report_error(config, "response body stream failed", "unknown exception");
    }
    if (writer.framing() == Framing::CloseDelimited) {
        socket.reset_on_close();
    }
}

std::string service_unavailable_response() {
    Response response = Response::error(Status::ServiceUnavailable);
    response.headers.set("Retry-After", "1");
    response.headers.set("Connection", "close");
    return serialize(response);
}

void log_access(const ServerConfig& config, std::string_view method, std::string_view target,
                Status status, std::size_t bytes_sent,
                std::chrono::microseconds duration) noexcept {
    if (!config.on_access) {
        return;
    }
    try {
        config.on_access({.method = method,
                          .target = target,
                          .status = status,
                          .bytes_sent = bytes_sent,
                          .duration = duration});
    } catch (const std::exception& e) {
        report_error(config, "access log failed", e.what());
    } catch (...) {
        report_error(config, "access log failed", "unknown exception");
    }
}

void report_error(const ServerConfig& config, std::string_view message) noexcept {
    if (!config.on_error) {
        return;
    }
    try {
        config.on_error(message);
    } catch (...) { // NOLINT(bugprone-empty-catch): a failing error hook has nowhere to report to
    }
}

void report_error(const ServerConfig& config, std::string_view context,
                  std::string_view detail) noexcept {
    if (!config.on_error) {
        return;
    }
    try {
        config.on_error(std::format("{}: {}", context, detail));
    } catch (...) { // NOLINT(bugprone-empty-catch): a failing error hook has nowhere to report to
    }
}

Connection::Connection(Socket socket, const Router& router, const ServerConfig& config,
                       const ThreadPool& pool, const TlsContext* tls)
    : transport_{std::move(socket), tls}
    , router_{router}
    , config_{config}
    , pool_{pool}
    , parser_{config.parser_limits} {}

void Connection::serve(const std::stop_token& stop) noexcept {
    try {
        serve_requests(stop);
    } catch (const std::exception& e) {
        report_error(config_, "connection error", e.what());
    } catch (...) {
        report_error(config_, "connection error", "unknown exception");
    }
}

void Connection::serve_requests(const std::stop_token& stop) {
    std::error_code ec;
    transport_.socket().set_send_timeout(config_.timeouts.write, ec);
    if (ec) {
        if (!is_disconnect(ec)) {
            report_error(config_, "setting send timeout failed", ec.message());
        }
        return;
    }

    for (std::size_t served = 1;; ++served) {
        ReadResult result = read_request(stop);

        if (std::holds_alternative<Close>(result)) {
            return;
        }

        if (const Status* status = std::get_if<Status>(&result)) {
            ResponseWriter writer{Response::error(*status), false, false, Version::Http11, config_};
            std::size_t bytes_sent = 0;
            static_cast<void>(send(writer, bytes_sent));
            log_access("-", "-", writer.status(), bytes_sent);
            close_gracefully();
            return;
        }

        const Request& request = std::get<Request>(result);

        // Decided after the handler ran, so a stop requested meanwhile is seen.
        //
        // Load shedding: while other connections are waiting with no worker
        // free to take them, keep-alive is refused. Otherwise idle keep-alive
        // clients could hold every worker while new connections queue for
        // seconds. Saying "Connection: close" now is better than closing
        // silently later, which races with the client sending its next request.
        ResponseWriter writer{router_.handle(request),
                              request.keep_alive() &&
                                  served < config_.max_requests_per_connection &&
                                  !stop.stop_requested() && !pool_.saturated(),
                              request.method == Method::Head, request.version, config_};

        std::size_t bytes_sent = 0;
        const bool sent = send(writer, bytes_sent);
        log_access(to_string(request.method), request.target, writer.status(), bytes_sent);

        if (!sent) {
            return;
        }
        if (!writer.keep_alive()) {
            close_gracefully();
            return;
        }
    }
}

Connection::ReadResult Connection::read_request(const std::stop_token& stop) {
    // Bytes left over from a pipelined request mean the next one has started.
    bool started = false;
    Clock::time_point deadline{};
    const Clock::time_point idle_deadline = Clock::now() + config_.timeouts.idle;
    const auto start_request = [&] {
        started = true;
        request_started_ = Clock::now();
        deadline = request_started_ + config_.timeouts.request;
    };
    if (!buffer_.empty()) {
        start_request();
    }

    for (;;) {
        if (auto parsed = try_parse()) {
            return std::move(*parsed);
        }

        // Once a request has started, all of it must arrive by its deadline,
        // even if the server is stopping: a graceful stop finishes requests
        // in progress. Before that the connection is idle: it may wait up to
        // the idle timeout, but in short slices, so the worker is given up
        // soon after the server stops or other connections need a worker.
        const auto now = Clock::now();
        if (now >= (started ? deadline : idle_deadline)) {
            return started ? ReadResult{Status::RequestTimeout} : ReadResult{Close{}};
        }
        const auto timeout = started
                                 ? at_least_1ms(deadline - now)
                                 : std::min(at_least_1ms(idle_deadline - now), idle_poll_interval);

        switch (receive(timeout)) {
        case Received::Data:
            if (!started) {
                start_request();
            }
            break;
        case Received::TimedOut:
            if (started) {
                return Status::RequestTimeout;
            }
            // Checked only after a wait for data, so a new connection whose
            // request has already arrived is still served during a stop.
            if (should_give_up_idle(stop)) {
                return Close{};
            }
            break; // Still idle; the loop rechecks the idle deadline.
        case Received::Closed:
            return Close{};
        }
    }
}

bool Connection::should_give_up_idle(const std::stop_token& stop) const noexcept {
    if (stop.stop_requested()) {
        return true;
    }
    // Under load, an idle connection is closed so a waiting one gets the
    // worker. One mid-handshake isn't idle: closing it would waste the
    // handshake, so it keeps the worker until its request arrives or the
    // idle deadline passes, like any slow client.
    return pool_.saturated() && !transport_.handshaking();
}

std::optional<Connection::ReadResult> Connection::try_parse() {
    const ParseResult result = parser_.parse(buffer_);
    buffer_.erase(0, result.consumed);

    switch (result.status) {
    case ParseStatus::Complete:
        return parser_.take_request();
    case ParseStatus::Error:
        return status_for(parser_.error().value_or(ParseError::BadRequest));
    case ParseStatus::NeedMore:
        if (parser_.take_continue()) {
            send_continue();
        }
        break;
    }
    return std::nullopt;
}

void Connection::send_continue() noexcept {
    std::error_code ec;
    static_cast<void>(transport_.write_all(std::as_bytes(std::span{continue_response}), ec));
}

Connection::Received Connection::receive(std::chrono::milliseconds timeout) {
    std::error_code ec;
    transport_.socket().set_receive_timeout(timeout, ec);
    if (!ec) {
        const std::size_t n = transport_.read_some(chunk_, ec);
        if (!ec && n > 0) {
            const auto received = std::span{chunk_}.first(n);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
            buffer_.append(reinterpret_cast<const char*>(received.data()), received.size());
            return Received::Data;
        }
        if (!ec) {
            return Received::Closed; // End of stream: the client closed, or the server is stopping.
        }
        if (ec == std::errc::timed_out) {
            // Part of a TLS record counts as data: a request has started,
            // though none of it can be decrypted yet.
            return transport_.request_arriving() ? Received::Data : Received::TimedOut;
        }
    }
    if (!is_disconnect(ec)) {
        report_error(config_, "read failed", ec.message());
    }
    return Received::Closed;
}

bool Connection::send(ResponseWriter& writer, std::size_t& bytes_sent) {
    try {
        while (const auto data = writer.next()) {
            std::error_code ec;
            bytes_sent += transport_.write_all(std::as_bytes(std::span{*data}), ec);
            if (ec) {
                if (!is_disconnect(ec)) {
                    report_error(config_, "write failed", ec.message());
                }
                return false;
            }
        }
    } catch (...) {
        report_stream_failure(config_, writer, transport_.socket());
        return false;
    }
    return true;
}

void Connection::log_access(std::string_view method, std::string_view target, Status status,
                            std::size_t bytes_sent) const {
    detail::log_access(
        config_, method, target, status, bytes_sent,
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - request_started_));
}

void Connection::close_gracefully() noexcept {
    // Closing a socket that still has unread input makes the kernel send an
    // RST, which can destroy the response before the client has read it. So
    // send FIN first (after TLS's close_notify), then discard what the
    // client is still sending (within limits) until it closes its side. The
    // discarded bytes are read from the socket, not decrypted.
    transport_.shutdown_write();
    Socket& socket = transport_.socket();
    std::error_code ec;
    socket.set_receive_timeout(linger_timeout, ec);
    if (ec) {
        return; // The connection is already gone.
    }

    const auto deadline = Clock::now() + linger_timeout;
    std::size_t drained = 0;
    while (drained < linger_max_bytes && Clock::now() < deadline) {
        const std::size_t n = socket.read_some(chunk_, ec);
        if (ec || n == 0) {
            return;
        }
        drained += n;
    }
}

} // namespace http::detail
