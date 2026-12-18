#include "options.hpp"

#include "http/version.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <system_error>

namespace app {

namespace {

constexpr int usage_error = 2; // The conventional exit status for bad arguments.
constexpr std::size_t max_threads = 1024;
constexpr std::size_t max_loops = 1024;

Exit error(std::string_view message) {
    return Exit{.status = usage_error,
                .message =
                    std::format("cpp_http_server: {}\nTry 'cpp_http_server --help'.\n", message)};
}

/// Parses a whole decimal number in [min, max]; rejects signs, spaces and
/// trailing characters.
template <typename T>
std::optional<T> parse_number(std::string_view text, T min, T max) {
    T value{};
    const char* const first = std::to_address(text.begin());
    const char* const last = std::to_address(text.end());
    const auto [end, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || end != last || value < min || value > max) {
        return std::nullopt;
    }
    return value;
}

std::optional<http::LogLevel> parse_log_level(std::string_view text) {
    for (const auto level : {http::LogLevel::Debug, http::LogLevel::Info, http::LogLevel::Warning,
                             http::LogLevel::Error}) {
        std::string name{http::to_string(level)};
        for (char& c : name) {
            c = static_cast<char>(c - 'A' + 'a'); // The names are upper-case ASCII letters.
        }
        if (text == name || (level == http::LogLevel::Warning && text == "warning")) {
            return level;
        }
    }
    return std::nullopt;
}

} // namespace

std::string usage() {
    return std::format(
        R"(Usage: cpp_http_server [options]

A small HTTP/1.1 and HTTP/2 server. Serves the files under --root, plus a few example
routes (/hello/{{name}}, /echo, /count/{{n}}).

Options:
  --host ADDRESS      IPv4 address to listen on (default: 127.0.0.1;
                      0.0.0.0 for all interfaces)
  -p, --port PORT     port to listen on, 0 for any free port (default: 8080)
  --root DIR          directory to serve files from (default: www)
  --list-dirs         list the files in directories without an index.html
  --no-gzip           don't compress responses, even for clients that accept
                      gzip
  --tls-cert FILE     serve HTTPS: the certificate chain, PEM (needs --tls-key)
  --tls-key FILE      the certificate's private key, PEM, unencrypted
  --tls-groups LIST   the key exchanges HTTPS clients may use, colon-separated
                      (e.g. X25519:P-256; default: OpenSSL's, which from
                      OpenSSL 3.5 include post-quantum X25519MLKEM768)
  --cors ORIGIN       let scripts from ORIGIN (e.g. https://example.com)
                      read responses; repeat for more origins, or give *
                      for any
  --io MODEL          threads: a thread pool, one connection per worker;
                      events: kqueue/epoll event loops, one per thread
                      (default: threads)

With --io threads:
  -t, --threads N     worker threads (default: 2 x cores, at least 4;
                      here {})
  --queue N           connections waiting for a worker before new ones get
                      503 (default: 256)

With --io events:
  --loops N           event loops, each on its own thread (default: one
                      per core; here {})
  --max-connections N open connections before new ones get 503
                      (default: 10000)
  --no-http2          serve HTTP/1.1 only; otherwise HTTP/2 too, over TLS
                      to clients that offer h2, and over plain TCP to
                      clients that start with its preface (in builds
                      with HTTP/2 only)

Logging and help:
  --log-level LEVEL   debug, info, warn or error (default: info)
  --no-access-log     don't log a line per request
  -h, --help          show this help and exit
  -V, --version       show the version and exit

Ctrl-C (SIGINT) or SIGTERM stops the server gracefully: it stops accepting,
finishes requests in progress and exits. A second signal exits at once.
SIGHUP reloads the TLS certificate and key, for renewals; if they don't
load, the server keeps the ones it has.
)",
        http::default_thread_count(), http::default_loop_count());
}

namespace {

/// Sets `target` to `value` if it is a count from 1 to `max`. Otherwise
/// returns a message naming the option's `what`.
std::optional<std::string> set_count(std::size_t& target, std::string_view value,
                                     std::string_view what,
                                     std::size_t max = std::numeric_limits<std::size_t>::max()) {
    const auto count = parse_number<std::size_t>(value, 1, max);
    if (!count) {
        if (max == std::numeric_limits<std::size_t>::max()) {
            return std::format("invalid {} '{}' (expected at least 1)", what, value);
        }
        return std::format("invalid {} '{}' (expected 1-{})", what, value, max);
    }
    target = *count;
    return std::nullopt;
}

/// Applies --tls-cert, --tls-key or --tls-groups, like set_option().
std::optional<std::string> set_tls_option(Options& options, std::string_view name,
                                          std::string_view value) {
    if (name == "--tls-cert") {
        options.tls_certificate = value;
    } else if (name == "--tls-key") {
        options.tls_key = value;
    } else { // --tls-groups
        if (value.empty()) {
            return std::string{"invalid TLS groups '' (expected e.g. X25519:P-256)"};
        }
        options.tls_groups = value;
    }
    return std::nullopt;
}

/// Checks that the TLS options make sense together. Returns a message
/// describing the problem, or nothing.
std::optional<std::string> check_tls_options(const Options& options) {
    if (options.tls_certificate.empty() != options.tls_key.empty()) {
        return std::string{"--tls-cert and --tls-key go together"};
    }
    if (!options.tls_groups.empty() && options.tls_certificate.empty()) {
        return std::string{"--tls-groups needs --tls-cert and --tls-key"};
    }
    return std::nullopt;
}

/// Applies an option that takes a value. Returns a message describing the
/// problem, or nothing on success. `name` must be one listed in
/// takes_value().
std::optional<std::string> set_option(Options& options, std::string_view name,
                                      std::string_view value) {
    if (name == "--host") {
        options.host = value;
    } else if (name == "-p" || name == "--port") {
        const auto port =
            parse_number<std::uint16_t>(value, 0, std::numeric_limits<std::uint16_t>::max());
        if (!port) {
            return std::format("invalid port '{}' (expected 0-65535)", value);
        }
        options.port = *port;
    } else if (name == "--root") {
        options.root = value;
    } else if (name.starts_with("--tls-")) {
        return set_tls_option(options, name, value);
    } else if (name == "--cors") {
        if (value.empty()) {
            return std::string{"invalid CORS origin '' (expected e.g. https://example.com or *)"};
        }
        options.cors_origins.emplace_back(value);
    } else if (name == "-t" || name == "--threads") {
        return set_count(options.threads, value, "thread count", max_threads);
    } else if (name == "--io") {
        if (value == "threads") {
            options.io = http::IoModel::Threads;
        } else if (value == "events") {
            options.io = http::IoModel::Events;
        } else {
            return std::format("invalid I/O model '{}' (expected threads or events)", value);
        }
    } else if (name == "--loops") {
        return set_count(options.loops, value, "loop count", max_loops);
    } else if (name == "--max-connections") {
        return set_count(options.max_connections, value, "connection limit");
    } else if (name == "--queue") {
        return set_count(options.queue, value, "queue size");
    } else { // --log-level
        const auto level = parse_log_level(value);
        if (!level) {
            return std::format("invalid log level '{}' (expected debug, info, warn or error)",
                               value);
        }
        options.log_level = *level;
    }
    return std::nullopt;
}

/// Options that take no value.
bool is_flag(std::string_view name) {
    return name == "--no-access-log" || name == "--list-dirs" || name == "--no-gzip" ||
           name == "--no-http2";
}

/// Applies an option for which is_flag() is true.
void set_flag(Options& options, std::string_view name) {
    if (name == "--list-dirs") {
        options.directory_listing = true;
    } else if (name == "--no-gzip") {
        options.compression = false;
    } else if (name == "--no-http2") {
        options.http2 = false;
    } else { // --no-access-log
        options.access_log = false;
    }
}

bool takes_value(std::string_view name) {
    static constexpr std::array names = {
        std::string_view{"--host"},       std::string_view{"-p"},
        std::string_view{"--port"},       std::string_view{"--root"},
        std::string_view{"-t"},           std::string_view{"--threads"},
        std::string_view{"--queue"},      std::string_view{"--log-level"},
        std::string_view{"--io"},         std::string_view{"--max-connections"},
        std::string_view{"--loops"},      std::string_view{"--cors"},
        std::string_view{"--tls-cert"},   std::string_view{"--tls-key"},
        std::string_view{"--tls-groups"},
    };
    return std::ranges::find(names, name) != names.end();
}

} // namespace

ParseResult parse_options(std::span<const std::string_view> args) {
    Options options;

    for (std::size_t i = 0; i < args.size(); ++i) {
        std::string_view name = args[i];
        std::optional<std::string_view> inline_value;
        if (const auto eq = name.find('=');
            name.starts_with("--") && eq != std::string_view::npos) {
            inline_value = name.substr(eq + 1);
            name = name.substr(0, eq);
        }

        if (name == "-h" || name == "--help") {
            return Exit{.status = 0, .message = usage()};
        }
        if (name == "-V" || name == "--version") {
            return Exit{.status = 0,
                        .message = std::format("cpp_http_server {}\n", http::version())};
        }
        if (is_flag(name)) {
            if (inline_value) {
                return error(std::format("option '{}' doesn't take a value", name));
            }
            set_flag(options, name);
            continue;
        }
        if (!takes_value(name)) {
            return error(std::format("unknown option '{}'", name));
        }

        std::string_view value;
        if (inline_value) {
            value = *inline_value;
        } else if (i + 1 < args.size()) {
            value = args[++i];
        } else {
            return error(std::format("option '{}' needs a value", name));
        }
        if (const auto problem = set_option(options, name, value)) {
            return error(*problem);
        }
    }
    if (const auto problem = check_tls_options(options)) {
        return error(*problem);
    }
    return options;
}

http::TlsOptions tls_options(const Options& options) {
    return {.certificate_chain = options.tls_certificate,
            .private_key = options.tls_key,
            .groups = options.tls_groups};
}

} // namespace app
