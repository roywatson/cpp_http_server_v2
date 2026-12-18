#pragma once

#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>

// OpenSSL's type, declared here so that this header doesn't pull in OpenSSL's.
struct ssl_ctx_st;

namespace http {

/// Where a TLS server finds its certificate and key, both PEM files, and
/// how it agrees keys with clients.
struct TlsOptions {
    /// The server's certificate, followed by any intermediate certificates
    /// a client needs to verify it (the "full chain" file).
    std::filesystem::path certificate_chain;
    /// The private key for the first certificate. Must not be encrypted.
    std::filesystem::path private_key;
    /// The key-exchange groups a client may use, in OpenSSL's list format:
    /// names separated by colons, such as "X25519:P-256". A client that
    /// supports none of them can't connect. Which one a connection uses is
    /// mostly the client's choice: with TLS 1.3, OpenSSL takes a group the
    /// client sent a key share for, if the list has one, rather than ask
    /// for another and cost a round trip. So the list decides what is
    /// allowed; its order matters little.
    ///
    /// Empty for OpenSSL's defaults. From OpenSSL 3.5 those prefer the
    /// post-quantum hybrid X25519MLKEM768, which protects recorded traffic
    /// against a future quantum computer but makes a full handshake cost
    /// the server a third to a half more CPU than X25519 alone.
    ///
    /// The initializer lets callers' designated initializers leave it out
    /// without a missing-field warning.
    std::string groups = {}; // NOLINT(readability-redundant-member-init)
};

/// A TLS configuration that failed to load.
class TlsError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// The server side of TLS: a certificate and key, and the settings every
/// connection uses. Created once and shared by all connections, from any
/// thread. Set it as ServerConfig::tls to serve HTTPS.
///
/// Settings:
/// - TLS 1.2 and 1.3 only, with OpenSSL's default ciphers, and its default
///   key-exchange groups unless TlsOptions::groups says otherwise.
/// - ALPN: "http/1.1" is selected when the client offers it. A client
///   offering only other protocols (such as "h2") gets no ALPN answer and
///   may continue with HTTP/1.1 or give up.
/// - No renegotiation, which TLS 1.2 clients could otherwise use to make
///   the server do expensive handshakes over one connection.
/// - A client closing without close_notify counts as a normal end of
///   stream: HTTP's own framing says whether a message was complete.
class TlsContext {
public:
    /// Loads the certificate chain and key and checks they match. Throws
    /// TlsError, naming the file and OpenSSL's reason, if anything fails,
    /// or if `options.groups` names a group OpenSSL doesn't know.
    explicit TlsContext(const TlsOptions& options);
    ~TlsContext();

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;
    TlsContext(TlsContext&&) = delete;
    TlsContext& operator=(TlsContext&&) = delete;

    /// OpenSSL's SSL_CTX, for creating connections. OpenSSL allows using it
    /// from several threads at once, as long as it isn't reconfigured.
    [[nodiscard]] ssl_ctx_st* native_handle() const noexcept { return context_; }

    /// The certificate's subject, e.g. "CN=localhost", for logging.
    [[nodiscard]] std::string subject() const;

private:
    ssl_ctx_st* context_ = nullptr;
};

/// A convenience for ServerConfig::tls.
[[nodiscard]] inline std::shared_ptr<const TlsContext> make_tls_context(const TlsOptions& options) {
    return std::make_shared<const TlsContext>(options);
}

} // namespace http
