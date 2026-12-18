#pragma once

#include "http/logger.hpp"
#include "http/server.hpp"
#include "http/tls.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace app {

/// The command-line settings for the cpp_http_server executable.
struct Options {
    std::string host = "127.0.0.1";
    std::uint16_t port = 8080;
    std::filesystem::path root = "www";
    http::IoModel io = http::IoModel::Threads;
    std::size_t threads = http::default_thread_count();
    std::size_t queue = 256;
    std::size_t loops = http::default_loop_count();
    std::size_t max_connections = 10000;
    http::LogLevel log_level = http::LogLevel::Info;
    bool access_log = true;
    /// List the contents of directories under --root that have no index file.
    bool directory_listing = false;
    /// Compress responses with gzip for clients that accept it.
    bool compression = true;
    /// With --io events, serve HTTP/2 to clients that ask for it, where the
    /// library has it built in.
    bool http2 = http::http2_available;
    /// Serve HTTPS with this certificate chain and key (PEM files); both or
    /// neither are set.
    std::filesystem::path tls_certificate;
    std::filesystem::path tls_key;
    /// The TLS key-exchange groups, in OpenSSL's list format; empty for
    /// OpenSSL's defaults. Only with a certificate.
    std::string tls_groups;
    /// Origins allowed to read responses through CORS; empty for none.
    std::vector<std::string> cors_origins;
};

/// Parsing stopped without Options to run with: after --help or --version
/// (status 0, message for stdout), or on a usage error (status 2, message
/// for stderr).
struct Exit {
    int status;
    std::string message;
};

using ParseResult = std::variant<Options, Exit>;

/// Parses the arguments after the program name. Options take a value either
/// as the next argument ("--port 9000") or after '=' ("--port=9000").
[[nodiscard]] ParseResult parse_options(std::span<const std::string_view> args);

[[nodiscard]] std::string usage();

/// The TLS settings `options` gives, for http::make_tls_context(). Only
/// meaningful with a certificate.
[[nodiscard]] http::TlsOptions tls_options(const Options& options);

} // namespace app
