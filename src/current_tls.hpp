#pragma once

// Private to the library: the TLS context a server gives new connections.

#include "http/tls.hpp"

#include <memory>
#include <mutex>
#include <utility>

namespace http::detail {

/// The TLS context for new connections, replaceable while the server runs
/// (Server::set_tls). A connection takes the current one when it is
/// created; its TLS session then holds its own reference to OpenSSL's
/// SSL_CTX, so it is unaffected by a later replacement. Thread-safe.
class CurrentTls {
public:
    explicit CurrentTls(std::shared_ptr<const TlsContext> tls)
        : tls_{std::move(tls)} {}

    [[nodiscard]] std::shared_ptr<const TlsContext> get() const {
        const std::scoped_lock lock{mutex_};
        return tls_;
    }

    void set(std::shared_ptr<const TlsContext> tls) {
        {
            const std::scoped_lock lock{mutex_};
            tls_.swap(tls);
        }
        // `tls` now holds the old context, freed here, outside the lock, if
        // nothing else is using it.
    }

private:
    mutable std::mutex mutex_;
    std::shared_ptr<const TlsContext> tls_;
};

} // namespace http::detail
