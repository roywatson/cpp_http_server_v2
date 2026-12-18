#pragma once

#include "http/request.hpp"
#include "http/response.hpp"
#include "http/router.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>

namespace http {

struct StaticFilesOptions {
    /// The route parameter holding the file's path, relative to the root.
    std::string param = "path";
    /// Served for a request to a directory, if present in that directory.
    std::string index_file = "index.html";
    /// Larger files are refused with 500. No limit by default: files over
    /// 256 KiB are streamed in 256 KiB pieces, so a file's size doesn't
    /// bound the memory it takes to serve. (Until 1.1, files were read
    /// whole, and the default limit was 64 MiB.)
    std::uintmax_t max_file_size = std::numeric_limits<std::uintmax_t>::max();
    /// Whether names starting with '.' (e.g. .git, .env) may be served.
    /// When false they get 404, as if they didn't exist.
    bool serve_hidden = false;
    /// Whether a directory without an index file is answered with a list of
    /// its contents (an HTML page) instead of 404. Off by default: a listing
    /// shows every file name, including ones nothing links to.
    bool directory_listing = false;
    /// The most entries a listing shows. A larger directory's listing is
    /// cut short, with a note saying so.
    std::size_t max_listing_entries = 10'000;
};

/// A route handler that serves files from a directory:
///
///     router.get("/{path...}", http::StaticFiles{"www"});
///
/// Requests can't escape the root directory:
/// - A ".." segment is refused with 403. (The path has already been
///   percent-decoded, so "%2e%2e" is caught too.)
/// - Symbolic links are resolved, and anything that resolves to a location
///   outside the root is refused with 403.
///
/// A directory is served through its index file. A request for a directory
/// without a trailing slash is redirected (301) to the same path with one, so
/// that relative links in the index page resolve correctly. There are no
/// directory listings unless `directory_listing` is set: a directory without
/// an index file is a 404.
///
/// A listing shows only what a request for each entry would get: hidden
/// names are left out (unless `serve_hidden`), and so are symbolic links
/// leading outside the root and anything that isn't a file or directory.
/// Names are HTML-escaped and links percent-encoded, so a file name can't
/// inject markup, and the page is sent with a Content-Security-Policy that
/// allows no scripts.
///
/// Responses carry Content-Type (from the file extension), ETag,
/// Last-Modified, and "X-Content-Type-Options: nosniff". HEAD works through
/// the router's GET fallback.
///
/// Conditional requests are answered from the file's metadata, without
/// reading it: a client revalidating its cached copy with If-None-Match or
/// If-Modified-Since gets 304 Not Modified if the file hasn't changed, and
/// If-Match or If-Unmodified-Since that don't hold get 412 (see
/// evaluate_preconditions()).
///
/// A GET with a Range header for one range gets just that part (206
/// Partial Content), or 416 if it starts past the end, so downloads can be
/// resumed and media players can seek. If-Range makes it conditional on the
/// client's copy being current. See evaluate_range().
class StaticFiles {
public:
    /// Throws std::filesystem::filesystem_error if `root` doesn't exist, or
    /// std::invalid_argument if it isn't a directory.
    explicit StaticFiles(const std::filesystem::path& root, StaticFilesOptions options = {});

    [[nodiscard]] Response operator()(const Request& request, const PathParams& params) const;

    /// The root directory, with symbolic links resolved.
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

private:
    [[nodiscard]] Response serve_directory(const Request& request,
                                           const std::filesystem::path& directory,
                                           bool has_trailing_slash) const;
    [[nodiscard]] Response list_directory(const Request& request,
                                          const std::filesystem::path& directory) const;
    [[nodiscard]] Response serve_file(const Request& request,
                                      const std::filesystem::path& file) const;

    std::filesystem::path root_;
    StaticFilesOptions options_;
};

} // namespace http
