#pragma once

// TLS for tests: self-signed certificates made at run time, and a blocking
// TLS client. Uses OpenSSL directly, independently of the server's code.

#include "http/socket.hpp"
#include "http/tls.hpp"
#include "support/http_client.hpp"
#include "support/temp_dir.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

struct ssl_st;
struct ssl_ctx_st;

namespace http::test {

/// A certificate and its private key, both PEM.
struct TestCertificate {
    std::string certificate_pem;
    std::string private_key_pem;
};

/// A new P-256 key and a self-signed certificate for "localhost" and
/// 127.0.0.1, valid from now for a day.
[[nodiscard]] TestCertificate make_test_certificate();

/// Writes `certificate` into `dir` and returns the options to load it.
[[nodiscard]] TlsOptions write_certificate(const TempDir& dir, const TestCertificate& certificate);

struct TlsClientOptions {
    /// Protocols to offer with ALPN; none if empty.
    std::vector<std::string> alpn{"http/1.1"};
    /// The highest TLS version to offer (e.g. TLS1_2_VERSION); 0 for any.
    int max_version = 0;
    /// The key-exchange groups to offer, in OpenSSL's list format; empty
    /// for OpenSSL's defaults. (The initializer spares designated
    /// initializers that leave it out a missing-field warning.)
    std::string groups = {}; // NOLINT(readability-redundant-member-init)
};

/// A blocking TLS client on a loopback connection, verifying the server's
/// certificate against `trusted` (and its name against "localhost").
class TlsClient {
public:
    /// Connects and completes the handshake. Throws std::runtime_error,
    /// with OpenSSL's reason, if either fails.
    TlsClient(std::uint16_t port, const TestCertificate& trusted,
              const TlsClientOptions& options = {});
    ~TlsClient();

    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;
    TlsClient(TlsClient&&) = delete;
    TlsClient& operator=(TlsClient&&) = delete;

    /// Writes all of `text`. Throws std::runtime_error on failure.
    void write(std::string_view text);

    /// Encrypts `text` into TLS records without sending them, so a test can
    /// send them in pieces with write_raw(). Throws std::runtime_error on
    /// failure.
    [[nodiscard]] std::string seal(std::string_view text);
    /// Sends bytes from seal() as they are.
    void write_raw(std::string_view bytes);

    /// Like Socket::read_some: 0 with no error at the end of the stream.
    [[nodiscard]] std::size_t read_some(std::span<std::byte> buffer, std::error_code& ec);

    [[nodiscard]] ClientResponse read_response(bool head_request = false);

    /// Whether the server ended the stream with TLS's close_notify (as
    /// opposed to just closing the connection). Meaningful after a read
    /// returned 0.
    [[nodiscard]] bool received_close_notify() const;

    /// The protocol ALPN selected, or "" if none.
    [[nodiscard]] std::string alpn() const;
    /// The TLS version, e.g. "TLSv1.3".
    [[nodiscard]] std::string version() const;
    /// The key-exchange group the handshake used, e.g. "x25519".
    [[nodiscard]] std::string group() const;

private:
    struct ContextDeleter {
        void operator()(ssl_ctx_st* context) const noexcept;
    };

    struct SessionDeleter {
        void operator()(ssl_st* ssl) const noexcept;
    };

    // Owned by unique_ptr, so a constructor that throws part way frees
    // what it made. Declared after the socket, so they're freed before it
    // closes.
    Socket socket_;
    std::unique_ptr<ssl_ctx_st, ContextDeleter> context_;
    std::unique_ptr<ssl_st, SessionDeleter> ssl_;
    std::string buffer_; ///< Bytes read past the last response.
};

} // namespace http::test
