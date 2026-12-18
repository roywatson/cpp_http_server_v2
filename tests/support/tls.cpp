#include "support/tls.hpp"

#include "support/net.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace http::test {

namespace {

using namespace std::chrono_literals;

[[noreturn]] void fail(const std::string& what) {
    std::string reasons;
    while (const unsigned long code = ERR_get_error()) {
        std::array<char, 256> text{};
        ERR_error_string_n(code, text.data(), text.size());
        reasons += std::string{reasons.empty() ? "" : "; "} + text.data();
    }
    throw std::runtime_error(what + ": " + (reasons.empty() ? "no OpenSSL error" : reasons));
}

template <typename T, void (*Free)(T*)>
struct Deleter {
    void operator()(T* p) const noexcept { Free(p); }
};

using PkeyPtr = std::unique_ptr<EVP_PKEY, Deleter<EVP_PKEY, &EVP_PKEY_free>>;
using X509Ptr = std::unique_ptr<X509, Deleter<X509, &X509_free>>;
using NamePtr = std::unique_ptr<X509_NAME, Deleter<X509_NAME, &X509_NAME_free>>;
using ExtensionPtr = std::unique_ptr<X509_EXTENSION, Deleter<X509_EXTENSION, &X509_EXTENSION_free>>;

/// BIO_free returns int, so it needs a wrapper to fit Deleter.
void free_bio(BIO* bio) {
    BIO_free(bio);
}

using BioPtr = std::unique_ptr<BIO, Deleter<BIO, &free_bio>>;

/// The contents of a memory BIO.
std::string contents(BIO* bio) {
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    return length > 0 ? std::string{data, static_cast<std::size_t>(length)} : std::string{};
}

using PkeyContextPtr = std::unique_ptr<EVP_PKEY_CTX, Deleter<EVP_PKEY_CTX, &EVP_PKEY_CTX_free>>;

/// A new P-256 key.
PkeyPtr generate_key() {
    const PkeyContextPtr context{EVP_PKEY_CTX_new_from_name(nullptr, "EC", nullptr)};
    EVP_PKEY* key = nullptr;
    if (!context || EVP_PKEY_keygen_init(context.get()) != 1 ||
        EVP_PKEY_CTX_set_group_name(context.get(), "P-256") != 1 ||
        EVP_PKEY_generate(context.get(), &key) != 1) {
        fail("generating a test key failed");
    }
    return PkeyPtr{key};
}

/// A client SSL_CTX, or null.
SSL_CTX* new_client_context() {
    // OpenSSL writes to the socket with write(2), which raises SIGPIPE if
    // the server has closed. The tests expect an error instead.
    static const bool ignoring_sigpipe = [] {
        static_cast<void>(std::signal(SIGPIPE, SIG_IGN));
        return true;
    }();
    static_cast<void>(ignoring_sigpipe);
    ERR_clear_error();
    return SSL_CTX_new(TLS_client_method());
}

} // namespace

TestCertificate make_test_certificate() {
    const PkeyPtr key{generate_key()};
    const X509Ptr certificate{X509_new()};
    const NamePtr name{X509_NAME_new()};
    if (!key || !certificate || !name) {
        fail("creating a test key failed");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): OpenSSL's unsigned char text
    const auto* common_name = reinterpret_cast<const unsigned char*>("localhost");
    if (X509_set_version(certificate.get(), X509_VERSION_3) != 1 ||
        ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1) != 1 ||
        X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) == nullptr ||
        X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 24L * 60 * 60) == nullptr ||
        X509_set_pubkey(certificate.get(), key.get()) != 1 ||
        X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, common_name, -1, -1, 0) != 1 ||
        X509_set_subject_name(certificate.get(), name.get()) != 1 ||
        X509_set_issuer_name(certificate.get(), name.get()) != 1) {
        fail("building a test certificate failed");
    }
    X509V3_CTX extension_context{};
    X509V3_set_ctx_nodb(&extension_context);
    X509V3_set_ctx(&extension_context, certificate.get(), certificate.get(), nullptr, nullptr, 0);
    const ExtensionPtr names{X509V3_EXT_conf_nid(nullptr, &extension_context, NID_subject_alt_name,
                                                 "DNS:localhost,IP:127.0.0.1")};
    if (!names || X509_add_ext(certificate.get(), names.get(), -1) != 1 ||
        X509_sign(certificate.get(), key.get(), EVP_sha256()) == 0) {
        fail("signing a test certificate failed");
    }

    const BioPtr certificate_out{BIO_new(BIO_s_mem())};
    const BioPtr key_out{BIO_new(BIO_s_mem())};
    if (!certificate_out || !key_out ||
        PEM_write_bio_X509(certificate_out.get(), certificate.get()) != 1 ||
        PEM_write_bio_PrivateKey(key_out.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) !=
            1) {
        fail("writing a test certificate failed");
    }
    return {.certificate_pem = contents(certificate_out.get()),
            .private_key_pem = contents(key_out.get())};
}

TlsOptions write_certificate(const TempDir& dir, const TestCertificate& certificate) {
    dir.write("cert.pem", certificate.certificate_pem);
    dir.write("key.pem", certificate.private_key_pem);
    return {.certificate_chain = dir.path() / "cert.pem", .private_key = dir.path() / "key.pem"};
}

void TlsClient::ContextDeleter::operator()(ssl_ctx_st* context) const noexcept {
    SSL_CTX_free(context);
}

void TlsClient::SessionDeleter::operator()(ssl_st* ssl) const noexcept {
    SSL_free(ssl);
}

TlsClient::TlsClient(std::uint16_t port, const TestCertificate& trusted,
                     const TlsClientOptions& options)
    : context_{new_client_context()} {
    if (!context_) {
        fail("creating the client TLS context failed");
    }
    // Trust exactly the test certificate.
    const BioPtr pem{BIO_new_mem_buf(trusted.certificate_pem.data(),
                                     static_cast<int>(trusted.certificate_pem.size()))};
    const X509Ptr anchor{PEM_read_bio_X509(pem.get(), nullptr, nullptr, nullptr)};
    if (!anchor || X509_STORE_add_cert(SSL_CTX_get_cert_store(context_.get()), anchor.get()) != 1) {
        fail("loading the trusted certificate failed");
    }
    SSL_CTX_set_verify(context_.get(), SSL_VERIFY_PEER, nullptr);
    if (options.max_version != 0) {
        SSL_CTX_set_max_proto_version(context_.get(), options.max_version);
    }
    if (!options.groups.empty() &&
        SSL_CTX_set1_groups_list(context_.get(), options.groups.c_str()) != 1) {
        fail("setting the groups failed");
    }
    if (!options.alpn.empty()) {
        // ALPN's wire format: each name preceded by its length.
        std::vector<unsigned char> wire;
        for (const std::string& protocol : options.alpn) {
            wire.push_back(static_cast<unsigned char>(protocol.size()));
            wire.insert(wire.end(), protocol.begin(), protocol.end());
        }
        if (SSL_CTX_set_alpn_protos(context_.get(), wire.data(),
                                    static_cast<unsigned int>(wire.size())) != 0) {
            fail("setting ALPN failed");
        }
    }

    socket_ = connect_loopback(port);
    socket_.set_receive_timeout(5s);
    ssl_.reset(SSL_new(context_.get()));
    // SNI. SSL_set_tlsext_host_name() is a macro with a C-style cast, which
    // GCC's -Wold-style-cast rejects, so this is what it expands to.
    std::array<char, 10> host_name{"localhost"};
    if (!ssl_ || SSL_set_fd(ssl_.get(), socket_.native_handle()) != 1 ||
        SSL_ctrl(ssl_.get(), SSL_CTRL_SET_TLSEXT_HOSTNAME, TLSEXT_NAMETYPE_host_name,
                 host_name.data()) != 1 ||
        X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl_.get()), "localhost", 0) != 1) {
        fail("creating the client TLS session failed");
    }
    if (SSL_connect(ssl_.get()) != 1) {
        fail("TLS handshake failed");
    }
}

TlsClient::~TlsClient() = default;

void TlsClient::write(std::string_view text) {
    ERR_clear_error();
    std::size_t written = 0;
    if (!text.empty() && SSL_write_ex(ssl_.get(), text.data(), text.size(), &written) != 1) {
        fail("TLS write failed");
    }
}

std::string TlsClient::seal(std::string_view text) {
    // Writes go to a memory BIO for the moment. SSL_set0_wbio releases the
    // session's reference to the socket BIO, so take one to put it back.
    BIO* socket_bio = SSL_get_wbio(ssl_.get());
    BIO* memory = BIO_new(BIO_s_mem());
    if (memory == nullptr || BIO_up_ref(socket_bio) != 1) {
        BIO_free(memory);
        fail("sealing TLS records failed");
    }
    SSL_set0_wbio(ssl_.get(), memory);
    ERR_clear_error();
    std::size_t written = 0;
    const bool ok = SSL_write_ex(ssl_.get(), text.data(), text.size(), &written) == 1;
    std::string records = contents(memory);
    SSL_set0_wbio(ssl_.get(), socket_bio); // Frees the memory BIO.
    if (!ok) {
        fail("sealing TLS records failed");
    }
    return records;
}

void TlsClient::write_raw(std::string_view bytes) {
    write_string(socket_, bytes);
}

std::size_t TlsClient::read_some(std::span<std::byte> buffer, std::error_code& ec) {
    ec.clear();
    ERR_clear_error();
    errno = 0; // SSL_ERROR_SYSCALL reads it below; a stale value would mask a clean close.
    std::size_t n = 0;
    const int result = SSL_read_ex(ssl_.get(), buffer.data(), buffer.size(), &n);
    if (result == 1) {
        return n;
    }
    switch (SSL_get_error(ssl_.get(), result)) {
    case SSL_ERROR_ZERO_RETURN:
        break; // close_notify.
    case SSL_ERROR_WANT_READ:
        ec = std::make_error_code(std::errc::timed_out); // The receive timeout.
        break;
    case SSL_ERROR_SYSCALL:
        // errno 0: the server closed without close_notify.
        if (errno != 0) {
            ec = std::error_code{errno, std::system_category()};
        }
        break;
    default:
        ec = std::make_error_code(std::errc::protocol_error);
        break;
    }
    ERR_clear_error();
    return 0;
}

ClientResponse TlsClient::read_response(bool head_request) {
    return test::read_response(
        [this](std::span<std::byte> chunk, std::error_code& ec) { return read_some(chunk, ec); },
        buffer_, head_request);
}

bool TlsClient::received_close_notify() const {
    return (static_cast<unsigned>(SSL_get_shutdown(ssl_.get())) &
            static_cast<unsigned>(SSL_RECEIVED_SHUTDOWN)) != 0;
}

std::string TlsClient::alpn() const {
    const unsigned char* data = nullptr;
    unsigned int length = 0;
    SSL_get0_alpn_selected(ssl_.get(), &data, &length);
    const std::span selected{data, data == nullptr ? 0 : length};
    return {selected.begin(), selected.end()};
}

std::string TlsClient::version() const {
    return SSL_get_version(ssl_.get());
}

std::string TlsClient::group() const {
    // SSL_get0_group_name would do, but needs OpenSSL 3.2.
    const auto id = static_cast<int>(SSL_get_negotiated_group(ssl_.get()));
    const char* name = SSL_group_to_name(ssl_.get(), id);
    return name != nullptr ? name : "";
}

} // namespace http::test
