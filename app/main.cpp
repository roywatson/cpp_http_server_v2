#include "http/logger.hpp"
#include "http/server.hpp"
#include "http/tls.hpp"
#include "http/version.hpp"
#include "options.hpp"
#include "reload_signal.hpp"
#include "routes.hpp"
#include "shutdown_signals.hpp"
#include "tls_reload.hpp"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

// Writes to stderr with std::fputs, which can't throw. This is best effort:
// if writing to stderr fails there is nothing more to do, so the results are
// discarded on purpose.
void report_fatal(const char* message) noexcept {
    static_cast<void>(std::fputs("fatal: ", stderr));
    static_cast<void>(std::fputs(message, stderr));
    static_cast<void>(std::fputs("\n", stderr));
}

http::ServerConfig make_config(const app::Options& options, http::Logger& log) {
    http::ServerConfig config;
    config.host = options.host;
    config.port = options.port;
    config.threads = options.threads;
    config.queue_capacity = options.queue;
    config.io = options.io;
    config.loops = options.loops;
    config.http2 = options.http2;
    config.max_connections = options.max_connections;
    if (!options.tls_certificate.empty()) {
        // Throws TlsError, naming the file, if the certificate or key won't load.
        config.tls = http::make_tls_context(app::tls_options(options));
        log.info("serving HTTPS as {}", config.tls->subject());
    }

    // The server calls these from its worker or loop threads; Logger is thread-safe
    // and never blocks on I/O. `log` outlives the server, so capturing it by
    // reference is safe.
    if (options.access_log) {
        config.on_access = [&log](const http::AccessLogEntry& entry) {
            log.info("\"{} {}\" {} {} {:.3f}ms", entry.method, entry.target,
                     http::code(entry.status), entry.bytes_sent,
                     static_cast<double>(entry.duration.count()) / 1000.0);
        };
    }
    config.on_error = [&log](std::string_view message) {
        log.error("{}", message);
    };
    return config;
}

int run(const app::Options& options) {
    http::Logger log{stdout, {.min_level = options.log_level}};

    http::Server server{make_config(options, log), app::make_router(options, log)};
    const app::ShutdownSignals signals{server};
    // SIGHUP reloads the certificate, as after a renewal; the server keeps
    // running. Destroyed before the server, so no reload outlives it.
    const app::ReloadSignal reload{[&] { app::reload_tls(server, options, log); }};

    const std::string model =
        options.io == http::IoModel::Threads
            ? std::format("{} threads", options.threads)
            : std::format("{} event loops{}", options.loops, options.http2 ? ", HTTP/2" : "");
    log.info("cpp_http_server {} listening on {}://{}:{} ({})", http::version(),
             options.tls_certificate.empty() ? "http" : "https", options.host, server.port(),
             model);
    server.run();
    log.info("stopped");
    return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        const std::span<char*> raw_args{argv, static_cast<std::size_t>(argc)};
        const std::vector<std::string_view> args(std::next(raw_args.begin()), raw_args.end());

        const app::ParseResult parsed = app::parse_options(args);
        if (const auto* exit = std::get_if<app::Exit>(&parsed)) {
            std::FILE* out = exit->status == 0 ? stdout : stderr;
            static_cast<void>(std::fputs(exit->message.c_str(), out));
            return exit->status;
        }
        return run(std::get<app::Options>(parsed));
    } catch (const std::exception& e) {
        report_fatal(e.what());
    } catch (...) {
        report_fatal("unknown exception");
    }
    return EXIT_FAILURE;
}
