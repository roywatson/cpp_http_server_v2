#include "tls_reload.hpp"

#include "http/tls.hpp"

#include <exception>
#include <memory>

namespace app {

void reload_tls(http::Server& server, const Options& options, http::Logger& log) {
    try {
        if (options.tls_certificate.empty()) {
            log.info("not serving HTTPS: no certificate to reload");
            return;
        }
        const std::shared_ptr<const http::TlsContext> tls =
            http::make_tls_context(tls_options(options));
        server.set_tls(tls);
        log.info("reloaded the TLS certificate: serving HTTPS as {}", tls->subject());
    } catch (const std::exception& e) {
        log.error("reloading the TLS certificate failed, so the old one stays: {}", e.what());
    }
}

} // namespace app
