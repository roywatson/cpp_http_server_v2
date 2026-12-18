#pragma once

#include "support/catch_strings.hpp"

// A minimal HTTP client and an in-process server fixture for integration tests.

#include "http/headers.hpp"
#include "http/router.hpp"
#include "http/server.hpp"
#include "http/socket.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <system_error>
#include <thread>

namespace http::test {

struct ClientResponse {
    int status{0};
    Headers headers;
    /// The body, decoded if it was sent chunked.
    std::string body;
    /// How many chunks a chunked body arrived in (0 if it wasn't chunked).
    std::size_t chunks{0};
};

/// Reads one response from `socket`. `buffer` carries bytes received past the
/// end of one response over to the next (for pipelining). Pass `head_request`
/// for a response to HEAD, which has no body despite its Content-Length or
/// Transfer-Encoding. A body is framed by Content-Length or chunked; a
/// response with neither has no body as far as this client is concerned.
///
/// Throws std::runtime_error if the connection closes or times out first.
[[nodiscard]] ClientResponse read_response(Socket& socket, std::string& buffer,
                                           bool head_request = false);

/// Reads up to `buffer.size()` bytes, like Socket::read_some.
using ByteReader = std::function<std::size_t(std::span<std::byte>, std::error_code&)>;

/// As above, reading through `read`: for a TLS connection, for example.
[[nodiscard]] ClientResponse read_response(const ByteReader& read, std::string& buffer,
                                           bool head_request = false);

/// Connects to 127.0.0.1:`port` with a receive timeout, so a test fails
/// rather than hangs if the server never answers.
[[nodiscard]] Socket connect_client(std::uint16_t port);

/// Whether the server has closed the connection: a read returns end of stream
/// (or a reset) within the socket's receive timeout.
[[nodiscard]] bool server_closed(Socket& socket);

/// Runs a Server on a background thread for the lifetime of the object.
class RunningServer {
public:
    RunningServer(ServerConfig config, Router router);
    ~RunningServer();

    RunningServer(const RunningServer&) = delete;
    RunningServer& operator=(const RunningServer&) = delete;
    RunningServer(RunningServer&&) = delete;
    RunningServer& operator=(RunningServer&&) = delete;

    [[nodiscard]] std::uint16_t port() const noexcept { return server_.port(); }

    [[nodiscard]] Server& server() noexcept { return server_; }

    /// Stops the server and waits for run() to return.
    void stop();

private:
    Server server_;
    std::jthread thread_;
};

/// A config suitable for tests: an ephemeral port and short timeouts.
[[nodiscard]] ServerConfig test_config(IoModel io = IoModel::Threads);

} // namespace http::test
