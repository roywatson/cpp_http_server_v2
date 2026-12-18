#pragma once

#include "http/logger.hpp"
#include "http/server.hpp"
#include "options.hpp"

namespace app {

/// Loads the certificate and key named in `options` again and gives them to
/// `server` for new connections, as after a certificate is renewed. If they
/// don't load (a renewal half written, a key that doesn't match), the
/// server keeps the certificate it has and the error is logged. Does
/// nothing but log when `options` names no certificate. Throws only if
/// logging does.
void reload_tls(http::Server& server, const Options& options, http::Logger& log);

} // namespace app
