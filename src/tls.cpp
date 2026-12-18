#include "http/tls.hpp"

#include "tls_error.hpp"
#include "transport.hpp" // offer_http2

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <array>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace http {

namespace detail {

std::string openssl_error_reason() {
    std::string reasons;
    // The oldest error first: usually the cause, the later ones its effects.
    while (const unsigned long code = ERR_get_error()) {
        std::array<char, 256> text{};
        ERR_error_string_n(code, text.data(), text.size());
        if (!reasons.empty()) {
            reasons += "; ";
        }
        reasons += text.data();
    }
    return reasons.empty() ? "unknown OpenSSL error" : reasons;
}

} // namespace detail

namespace {

/// The ALPN protocols this server speaks, most preferred first, in ALPN's
/// wire format: each name after a length byte. "h2" only where the
/// connection's I/O model serves HTTP/2 (detail::offer_http2).
constexpr std::array<unsigned char, 12> h2_and_http11_alpn{2,   'h', '2', 8,   'h', 't',
                                                           't', 'p', '/', '1', '.', '1'};
constexpr std::span<const unsigned char> http11_alpn = std::span{h2_and_http11_alpn}.subspan(3);

/// The ex_data index marking a session that may use HTTP/2.
int http2_index() {
    static const int index = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return index;
}

/// Chooses "h2" (if the session may use it) or "http/1.1" from the
/// protocols the client offers, in this server's order of preference.
// The signature is OpenSSL's callback type.
// NOLINTNEXTLINE(misc-const-correctness)
int select_alpn(SSL* ssl, const unsigned char** out, unsigned char* out_length,
                const unsigned char* offered, unsigned int offered_length, void* /*arg*/) {
    const std::span<const unsigned char> ours =
        SSL_get_ex_data(ssl, http2_index()) != nullptr
            ? std::span<const unsigned char>{h2_and_http11_alpn}
            : http11_alpn;
    unsigned char* selected = nullptr;
    // SSL_select_next_proto takes non-const pointers but doesn't write
    // through them.
    // NOLINTBEGIN(cppcoreguidelines-pro-type-const-cast)
    const int result =
        SSL_select_next_proto(&selected, out_length, const_cast<unsigned char*>(ours.data()),
                              static_cast<unsigned int>(ours.size()), offered, offered_length);
    // NOLINTEND(cppcoreguidelines-pro-type-const-cast)
    if (result != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_NOACK; // Carry on without ALPN.
    }
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}

[[noreturn]] void fail(std::string_view what) {
    throw TlsError(std::format("{}: {}", what, detail::openssl_error_reason()));
}

} // namespace

namespace detail {

void offer_http2(ssl_st* ssl) noexcept {
    // Any non-null value marks it: the session itself will do.
    static_cast<void>(SSL_set_ex_data(ssl, http2_index(), ssl));
}

} // namespace detail

TlsContext::TlsContext(const TlsOptions& options) {
    ERR_clear_error();
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{SSL_CTX_new(TLS_server_method()),
                                                              &SSL_CTX_free};
    if (!context) {
        fail("creating the TLS context failed");
    }
    if (SSL_CTX_set_min_proto_version(context.get(), TLS1_2_VERSION) != 1) {
        fail("setting the minimum TLS version failed");
    }
    SSL_CTX_set_options(context.get(), SSL_OP_NO_RENEGOTIATION | SSL_OP_IGNORE_UNEXPECTED_EOF);
    // Partial writes and a moving buffer suit write_some() on non-blocking
    // sockets. Releasing buffers saves about 34 KiB per idle connection.
    SSL_CTX_set_mode(context.get(), SSL_MODE_ENABLE_PARTIAL_WRITE |
                                        SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER |
                                        SSL_MODE_RELEASE_BUFFERS);
    SSL_CTX_set_alpn_select_cb(context.get(), &select_alpn, nullptr);
    if (!options.groups.empty() &&
        SSL_CTX_set1_groups_list(context.get(), options.groups.c_str()) != 1) {
        // OpenSSL gives no reason here: it only skips names it doesn't know.
        ERR_clear_error();
        throw TlsError(std::format("the TLS groups '{}' aren't all known to OpenSSL (expected "
                                   "names such as X25519, P-256 or X25519MLKEM768)",
                                   options.groups));
    }

    const std::string chain = options.certificate_chain.string();
    const std::string key = options.private_key.string();
    if (SSL_CTX_use_certificate_chain_file(context.get(), chain.c_str()) != 1) {
        fail(std::format("loading the certificate chain '{}' failed", chain));
    }
    if (SSL_CTX_use_PrivateKey_file(context.get(), key.c_str(), SSL_FILETYPE_PEM) != 1) {
        // OpenSSL compares the key with the certificate while loading it.
        if (ERR_GET_REASON(ERR_peek_last_error()) == X509_R_KEY_VALUES_MISMATCH) {
            fail(
                std::format("the private key '{}' doesn't match the certificate '{}'", key, chain));
        }
        fail(std::format("loading the private key '{}' failed", key));
    }
    if (SSL_CTX_check_private_key(context.get()) != 1) {
        fail(std::format("the private key '{}' doesn't match the certificate '{}'", key, chain));
    }
    context_ = context.release();
}

TlsContext::~TlsContext() {
    SSL_CTX_free(context_);
}

std::string TlsContext::subject() const {
    const X509* certificate = SSL_CTX_get0_certificate(context_);
    if (certificate == nullptr) {
        return {};
    }
    const std::unique_ptr<BIO, decltype(&BIO_free)> out{BIO_new(BIO_s_mem()), &BIO_free};
    if (!out ||
        X509_NAME_print_ex(out.get(), X509_get_subject_name(certificate), 0, XN_FLAG_RFC2253) < 0) {
        ERR_clear_error();
        return {};
    }
    char* data = nullptr;
    const long length = BIO_get_mem_data(out.get(), &data);
    return length > 0 ? std::string{data, static_cast<std::size_t>(length)} : std::string{};
}

} // namespace http
