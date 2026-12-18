#include "transport.hpp"

#include "tls_error.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <climits>
#include <cstddef>
#include <format>
#include <string_view>

namespace http::detail {

namespace {

// ---- A BIO over Transport's Socket ---------------------------------------
//
// OpenSSL's own socket BIO writes with write(2), which raises SIGPIPE when
// the peer has gone. This one goes through Socket, which uses MSG_NOSIGNAL,
// and keeps Socket's error codes, so the caller can tell a timeout on a
// blocking socket from would-block on a non-blocking one.

[[nodiscard]] Transport& transport_of(BIO* bio) noexcept {
    return *static_cast<Transport*>(BIO_get_data(bio));
}

/// OpenSSL passes lengths as int; never ask for more than that.
[[nodiscard]] std::size_t clamp_length(int length) noexcept {
    return length > 0 ? static_cast<std::size_t>(length) : 0;
}

int socket_bio_read(BIO* bio, char* data, int length) {
    BIO_clear_retry_flags(bio);
    const int n =
        transport_of(bio).bio_read(std::as_writable_bytes(std::span{data, clamp_length(length)}));
    if (n == Transport::bio_retry) {
        BIO_set_retry_read(bio);
    }
    return n < 0 ? -1 : n;
}

int socket_bio_write(BIO* bio, const char* data, int length) {
    BIO_clear_retry_flags(bio);
    const int n = transport_of(bio).bio_write(std::as_bytes(std::span{data, clamp_length(length)}));
    if (n == Transport::bio_retry) {
        BIO_set_retry_write(bio);
    }
    return n < 0 ? -1 : n;
}

long socket_bio_ctrl(BIO* /*bio*/, int command, long /*number*/, void* /*pointer*/) {
    // Writes go straight to the socket, so a flush has nothing to do. Other
    // controls aren't supported.
    return command == BIO_CTRL_FLUSH ? 1 : 0;
}

/// The BIO type, created once. Never freed: it is needed until exit.
[[nodiscard]] BIO_METHOD* socket_bio_method() {
    static BIO_METHOD* const method = [] {
        const int index = BIO_get_new_index();
        if (index < 0) {
            return static_cast<BIO_METHOD*>(nullptr);
        }
        const auto type = static_cast<int>(static_cast<unsigned>(index) |
                                           static_cast<unsigned>(BIO_TYPE_SOURCE_SINK));
        BIO_METHOD* created = BIO_meth_new(type, "http::Socket");
        if (created == nullptr || BIO_meth_set_read(created, &socket_bio_read) != 1 ||
            BIO_meth_set_write(created, &socket_bio_write) != 1 ||
            BIO_meth_set_ctrl(created, &socket_bio_ctrl) != 1) {
            BIO_meth_free(created);
            return static_cast<BIO_METHOD*>(nullptr);
        }
        return created;
    }();
    return method;
}

} // namespace

bool is_retry(const std::error_code& ec) noexcept {
    return ec == std::errc::operation_would_block || ec == std::errc::timed_out;
}

Transport::Transport(Socket socket, const TlsContext* tls, bool offer_http2)
    : socket_{std::move(socket)} {
    if (tls == nullptr) {
        return;
    }
    ERR_clear_error();
    SSL* ssl = SSL_new(tls->native_handle());
    const BIO_METHOD* method = socket_bio_method();
    BIO* bio = method != nullptr ? BIO_new(method) : nullptr;
    if (ssl == nullptr || bio == nullptr) {
        BIO_free(bio);
        SSL_free(ssl);
        throw TlsError(std::format("creating a TLS session failed: {}", openssl_error_reason()));
    }
    BIO_set_data(bio, this);
    BIO_set_init(bio, 1);
    SSL_set_bio(ssl, bio, bio); // The session owns the BIO now.
    SSL_set_accept_state(ssl);  // The server side: the first read handshakes.
    if (offer_http2) {
        detail::offer_http2(ssl);
    }
    ssl_ = ssl;
}

Transport::~Transport() {
    SSL_free(ssl_);
}

int Transport::bio_read(std::span<std::byte> buffer) noexcept {
    const std::size_t n = socket_.read_some(buffer, io_error_);
    if (io_error_) {
        return is_retry(io_error_) ? bio_retry : bio_failed;
    }
    received_ = received_ || n > 0;
    return static_cast<int>(n); // At most the int length OpenSSL asked for.
}

int Transport::bio_write(std::span<const std::byte> data) noexcept {
    const std::size_t n = socket_.write_some(data, io_error_);
    if (io_error_) {
        return is_retry(io_error_) ? bio_retry : bio_failed;
    }
    return static_cast<int>(n);
}

bool Transport::handshake_done() const noexcept {
    return ssl_ == nullptr || SSL_is_init_finished(ssl_) == 1;
}

bool Transport::negotiated_http2() const noexcept {
    if (ssl_ == nullptr || SSL_is_init_finished(ssl_) != 1) {
        return false;
    }
    const unsigned char* protocol = nullptr;
    unsigned int length = 0;
    SSL_get0_alpn_selected(ssl_, &protocol, &length);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes to chars
    return std::string_view{reinterpret_cast<const char*>(protocol), length} == "h2";
}

bool Transport::handshaking() const noexcept {
    return ssl_ != nullptr && received_ && SSL_is_init_finished(ssl_) != 1;
}

bool Transport::request_arriving() const noexcept {
    // SSL_has_pending also counts a record read in part.
    return ssl_ != nullptr && SSL_is_init_finished(ssl_) == 1 && SSL_has_pending(ssl_) == 1;
}

void Transport::classify(int result, std::error_code& ec) noexcept {
    switch (SSL_get_error(ssl_, result)) {
    case SSL_ERROR_ZERO_RETURN:
        ec.clear(); // close_notify, or (SSL_OP_IGNORE_UNEXPECTED_EOF) a plain close.
        break;
    case SSL_ERROR_WANT_READ:
        wants_ = Interest::Read;
        ec = is_retry(io_error_) ? io_error_ : make_error_code(std::errc::operation_would_block);
        break;
    case SSL_ERROR_WANT_WRITE:
        wants_ = Interest::Write;
        ec = is_retry(io_error_) ? io_error_ : make_error_code(std::errc::operation_would_block);
        break;
    case SSL_ERROR_SYSCALL:
        // The socket failed: its error, if it gave one.
        ec = io_error_ ? io_error_ : make_error_code(std::errc::connection_reset);
        break;
    default: // SSL_ERROR_SSL: a protocol error, such as a failed handshake.
        ec = make_error_code(std::errc::protocol_error);
        break;
    }
    // The thread's error queue is shared by every connection it serves; a
    // failure here mustn't show up in the next one's.
    ERR_clear_error();
}

std::size_t Transport::read_some(std::span<std::byte> buffer, std::error_code& ec) noexcept {
    if (ssl_ == nullptr) {
        wants_ = Interest::Read;
        return socket_.read_some(buffer, ec);
    }
    ec.clear();
    io_error_.clear();
    ERR_clear_error();
    std::size_t n = 0;
    const int result = SSL_read_ex(ssl_, buffer.data(), buffer.size(), &n);
    if (result == 1) {
        return n;
    }
    classify(result, ec);
    return 0;
}

std::size_t Transport::write_some(std::span<const std::byte> data, std::error_code& ec) noexcept {
    if (ssl_ == nullptr) {
        wants_ = Interest::Write;
        return socket_.write_some(data, ec);
    }
    ec.clear();
    if (data.empty()) {
        return 0;
    }
    io_error_.clear();
    ERR_clear_error();
    std::size_t n = 0;
    const int result = SSL_write_ex(ssl_, data.data(), data.size(), &n);
    if (result == 1) {
        return n;
    }
    classify(result, ec);
    return 0;
}

std::size_t Transport::write_all(std::span<const std::byte> data, std::error_code& ec) noexcept {
    if (ssl_ == nullptr) {
        return socket_.write_all(data, ec);
    }
    ec.clear();
    std::size_t written = 0;
    while (written < data.size()) {
        written += write_some(data.subspan(written), ec);
        if (ec) {
            break;
        }
    }
    return written;
}

void Transport::shutdown_write() noexcept {
    if (ssl_ != nullptr && SSL_is_init_finished(ssl_) == 1) {
        // Sends close_notify once, without waiting for the client's: the
        // caller drains or closes the connection itself.
        io_error_.clear();
        ERR_clear_error();
        static_cast<void>(SSL_shutdown(ssl_));
        ERR_clear_error();
    }
    socket_.shutdown(ShutdownMode::Write);
}

} // namespace http::detail
