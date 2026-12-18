#pragma once

// Private to the library: a connection's byte stream, plain or TLS.

#include "http/poller.hpp" // Interest
#include "http/socket.hpp"
#include "http/tls.hpp"

#include <cstddef>
#include <span>
#include <system_error>

// OpenSSL's types, declared here so that this header doesn't pull in OpenSSL's.
struct ssl_st;
struct bio_st;

namespace http::detail {

/// Lets ALPN select "h2" on `ssl`, a session of a TlsContext. Defined with
/// the ALPN callback, in tls.cpp.
void offer_http2(ssl_st* ssl) noexcept;

/// Errors that mean "try again": the socket isn't ready, or (blocking) a
/// timeout expired.
[[nodiscard]] bool is_retry(const std::error_code& ec) noexcept;

/// A connection's socket, and with TLS, its OpenSSL session. Reads and
/// writes go through here, so the I/O models handle HTTP and HTTPS alike.
///
/// The read and write functions behave like Socket's, error codes included:
/// on a blocking socket a timeout is `timed_out`, on a non-blocking one
/// `operation_would_block`. With TLS, either can happen on a read *or* a
/// write: OpenSSL may need to send handshake messages before it can read,
/// or receive some before it can write. After `operation_would_block`,
/// wants() says what to wait for.
///
/// The TLS handshake isn't a separate step. The server's first read
/// performs it, so a connection whose handshake hasn't finished looks like
/// one whose request hasn't arrived yet, and is timed out the same way.
/// A handshake that fails (a client speaking plain HTTP to the TLS port,
/// say) is reported as `std::errc::protocol_error`.
///
/// Neither copyable nor movable: OpenSSL holds a pointer to it.
class Transport {
public:
    /// A plain connection when `tls` is null, a TLS one otherwise. With
    /// `offer_http2`, ALPN selects "h2" for a client that offers it;
    /// otherwise only "http/1.1". Throws std::bad_alloc, or TlsError if
    /// OpenSSL can't create the session.
    Transport(Socket socket, const TlsContext* tls, bool offer_http2 = false);
    ~Transport();

    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;

    [[nodiscard]] Socket& socket() noexcept { return socket_; }

    [[nodiscard]] bool is_tls() const noexcept { return ssl_ != nullptr; }

    /// Reads up to `buffer.size()` bytes of application data. 0 with no
    /// error means the peer closed the connection (with or without TLS's
    /// close_notify).
    [[nodiscard]] std::size_t read_some(std::span<std::byte> buffer, std::error_code& ec) noexcept;

    /// Writes as much of `data` as possible without waiting (non-blocking)
    /// or at least one byte (blocking). After `operation_would_block`, call
    /// again with the same data, once the socket is ready for wants().
    std::size_t write_some(std::span<const std::byte> data, std::error_code& ec) noexcept;

    /// Writes all of `data` on a blocking socket.
    std::size_t write_all(std::span<const std::byte> data, std::error_code& ec) noexcept;

    /// Whether a TLS handshake has begun (some of it has arrived) and not
    /// finished. Such a connection is busy, not idle, though no request
    /// has arrived yet.
    [[nodiscard]] bool handshaking() const noexcept;
    /// Whether part of a TLS record has arrived after the handshake: data
    /// on its way that can't be decrypted until the rest arrives. For the
    /// HTTP code, a request has started. Always false without TLS, whose
    /// bytes are returned as they arrive.
    [[nodiscard]] bool request_arriving() const noexcept;

    /// Whether the TLS handshake has finished, with ALPN selecting "h2".
    [[nodiscard]] bool negotiated_http2() const noexcept;

    /// Whether the TLS handshake has finished (with whatever ALPN chose).
    /// Always true without TLS.
    [[nodiscard]] bool handshake_done() const noexcept;

    /// After an `operation_would_block`, what the socket must be ready for.
    [[nodiscard]] Interest wants() const noexcept { return wants_; }

    /// Ends the sending direction: TLS's close_notify (if the handshake
    /// finished, and without waiting), then FIN. Errors are ignored: they
    /// only mean the connection is already gone.
    void shutdown_write() noexcept;

    /// The socket I/O OpenSSL asked for, called back by OpenSSL only. They
    /// return a byte count (0: end of stream), or bio_retry if the socket
    /// isn't ready or timed out, or bio_failed if it failed.
    static constexpr int bio_retry = -1;
    static constexpr int bio_failed = -2;
    int bio_read(std::span<std::byte> buffer) noexcept;
    int bio_write(std::span<const std::byte> data) noexcept;

private:
    /// Turns the result of an SSL_read or SSL_write into an error code and
    /// wants_.
    void classify(int result, std::error_code& ec) noexcept;

    Socket socket_;
    ssl_st* ssl_ = nullptr;
    /// The error from the socket in the last bio_read or bio_write.
    std::error_code io_error_;
    Interest wants_ = Interest::Read;
    /// Whether any bytes have arrived from the socket.
    bool received_ = false;
};

} // namespace http::detail
