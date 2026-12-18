#include "http/static_files.hpp"

#include "ascii.hpp"
#include "http/conditional.hpp"
#include "http/http_date.hpp"
#include "http/mime.hpp"
#include "http/range.hpp"
#include "http/url.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <ios>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace http {

namespace fs = std::filesystem;

namespace {

/// Whether `path` is `root` or inside it. Both must be canonical.
///
/// Compares path elements rather than strings, so "/srv/www2" doesn't count
/// as inside "/srv/www".
[[nodiscard]] bool is_within(const fs::path& path, const fs::path& root) {
    const auto [root_end, path_end] = std::ranges::mismatch(root, path);
    return root_end == root.end();
}

/// Resolves symbolic links in `path` and checks that the result stays inside
/// `root`. Returns the resolved path, or the status to answer with.
[[nodiscard]] std::variant<fs::path, Status> resolve(const fs::path& path, const fs::path& root) {
    std::error_code ec;
    fs::path resolved = fs::canonical(path, ec);
    if (ec) {
        return ec == std::errc::permission_denied ? Status::Forbidden : Status::NotFound;
    }
    if (!is_within(resolved, root)) {
        return Status::Forbidden;
    }
    return resolved;
}

[[nodiscard]] Response redirect(Status status, std::string location) {
    Response response = Response::text(status, location + "\n");
    response.headers.set("Location", std::move(location));
    return response;
}

/// One row of a directory listing.
struct ListingEntry {
    std::string name;
    bool is_directory = false;
    std::uintmax_t size = 0;
    std::optional<std::chrono::sys_seconds> modified;
};

/// The listing row for `path`, or nullopt if a request for it would be
/// refused or isn't a file or directory, so the listing never shows what
/// the server won't serve.
[[nodiscard]] std::optional<ListingEntry> listing_entry(const fs::path& path, const fs::path& root,
                                                        bool serve_hidden) {
    ListingEntry entry{.name = path.filename().string(),
                       .is_directory = false,
                       .size = 0,
                       .modified = std::nullopt};
    if (entry.name.starts_with('.') && !serve_hidden) {
        return std::nullopt;
    }
    // Symbolic links are followed, and must stay inside the root.
    const auto resolved = resolve(path, root);
    const auto* target = std::get_if<fs::path>(&resolved);
    if (target == nullptr) {
        return std::nullopt;
    }
    std::error_code ec;
    const fs::file_status status = fs::status(*target, ec);
    if (fs::is_directory(status)) {
        entry.is_directory = true;
    } else if (fs::is_regular_file(status)) {
        entry.size = fs::file_size(*target, ec);
        if (ec) {
            return std::nullopt;
        }
    } else {
        return std::nullopt; // Devices, sockets, FIFOs: never served.
    }
    if (const auto modified = fs::last_write_time(*target, ec); !ec) {
        entry.modified =
            std::chrono::floor<std::chrono::seconds>(std::chrono::file_clock::to_sys(modified));
    }
    return entry;
}

/// Escapes the characters that are special in HTML text and attributes.
[[nodiscard]] std::string html_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

/// The HTML page listing `entries` for the directory at URL path `path`.
[[nodiscard]] std::string listing_page(std::string_view path,
                                       const std::vector<ListingEntry>& entries, bool truncated,
                                       std::size_t max_entries) {
    const std::string title = "Index of " + html_escape(path);
    std::string out =
        std::format("<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
                    "<title>{0}</title>\n<style>\n"
                    "body {{ font-family: system-ui, sans-serif; margin: 2rem; }}\n"
                    "table {{ border-collapse: collapse; }}\n"
                    "th, td {{ padding: 0.2rem 1rem 0.2rem 0; text-align: left; }}\n"
                    "td.size {{ text-align: right; font-variant-numeric: tabular-nums; }}\n"
                    "</style>\n</head>\n<body>\n<h1>{0}</h1>\n<table>\n"
                    "<tr><th>Name</th><th>Size</th><th>Last modified (UTC)</th></tr>\n",
                    title);
    const auto sink = std::back_inserter(out);
    if (path != "/") {
        out += "<tr><td><a href=\"../\">../</a></td><td></td><td></td></tr>\n";
    }
    for (const ListingEntry& entry : entries) {
        const std::string_view slash = entry.is_directory ? "/" : "";
        // "./" keeps a name such as "javascript:x" from being read as a URL
        // scheme; percent-encoding covers '#', '?', '%' and the rest.
        std::format_to(sink, "<tr><td><a href=\"./{}{}\">{}{}</a></td>",
                       percent_encode_path(entry.name), slash, html_escape(entry.name), slash);
        if (entry.is_directory) {
            out += "<td class=\"size\">-</td>";
        } else {
            std::format_to(sink, "<td class=\"size\">{}</td>", entry.size);
        }
        if (entry.modified) {
            std::format_to(sink, "<td>{:%Y-%m-%d %H:%M}</td></tr>\n", *entry.modified);
        } else {
            out += "<td></td></tr>\n";
        }
    }
    out += "</table>\n";
    if (truncated) {
        std::format_to(sink, "<p>Only the first {} entries are shown.</p>\n", max_entries);
    }
    out += "</body>\n</html>\n";
    return out;
}

/// The ETag and Last-Modified date for a file of `size` bytes.
///
/// The tag combines the size and the modification time in nanoseconds,
/// like nginx's, so it changes whenever the file is rewritten. It is a
/// strong tag: on file systems with nanosecond timestamps (APFS, ext4,
/// XFS), two versions of a file can't share both. On a file system with
/// coarse timestamps, a same-size rewrite within one tick would keep the
/// tag; a server that cared would hash the contents instead.
[[nodiscard]] Validators validators(const fs::path& file, std::uintmax_t size) {
    std::error_code ec;
    const fs::file_time_type modified = fs::last_write_time(file, ec);
    if (ec) {
        return {};
    }
    // file_clock's epoch and duration type vary by library (an __int128
    // count in libc++), so convert to system time first.
    const auto system_time = std::chrono::file_clock::to_sys(modified);
    const auto nanoseconds =
        std::chrono::duration_cast<std::chrono::nanoseconds>(system_time.time_since_epoch());

    // RFC 9110 forbids a Last-Modified later than the response's Date, which
    // a file touched with a future time, or a clock step, would produce.
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const auto last_modified = std::min(std::chrono::floor<std::chrono::seconds>(system_time), now);

    return Validators{
        .etag =
            EntityTag{.opaque = std::format("{:x}-{:x}", size, nanoseconds.count()), .weak = false},
        .last_modified = last_modified,
    };
}

/// The pieces a large file is streamed in, and the size up to which a file
/// is read whole instead. Large enough that the cost of a read and a write
/// per piece is lost in the copying: with 256 KiB, a 60 MB file downloaded
/// about 10% faster than when read whole, and 20% faster than with 64 KiB.
constexpr std::size_t file_piece_size = std::size_t{256} * 1024;

/// A body stream reading the `size` bytes of `in`, a piece at a time.
[[nodiscard]] BodyStream read_pieces(std::shared_ptr<std::ifstream> in, std::uintmax_t size) {
    return [in = std::move(in), remaining = size]() mutable -> std::optional<std::string> {
        if (remaining == 0) {
            return std::nullopt;
        }
        std::string piece(
            static_cast<std::size_t>(std::min<std::uintmax_t>(remaining, file_piece_size)), '\0');
        in->read(piece.data(), static_cast<std::streamsize>(piece.size()));
        if (std::cmp_not_equal(in->gcount(), piece.size())) {
            // The file shrank while being sent. Its Content-Length is out,
            // so the connection is abandoned and the client sees a short body.
            throw std::runtime_error("file changed while being sent");
        }
        remaining -= piece.size();
        return piece;
    };
}

} // namespace

StaticFiles::StaticFiles(const fs::path& root, StaticFilesOptions options)
    : root_{fs::canonical(root)}
    , options_{std::move(options)} {
    if (!fs::is_directory(root_)) {
        throw std::invalid_argument("static file root is not a directory: " + root_.string());
    }
}

Response StaticFiles::operator()(const Request& request, const PathParams& params) const {
    const std::string_view relative = params.get(options_.param).value_or("");
    const bool has_trailing_slash = relative.empty() || relative.ends_with('/');

    // Lexical checks first, on the decoded path, before touching the disk.
    fs::path path = root_;
    std::string_view rest = relative;
    while (!rest.empty()) {
        const auto [segment, tail] = detail::split_once(rest, '/');
        rest = tail;
        if (segment.empty() || segment == ".") {
            continue;
        }
        if (segment == "..") {
            return Response::error(Status::Forbidden);
        }
        if (segment.starts_with('.') && !options_.serve_hidden) {
            return Response::error(Status::NotFound);
        }
        // No file name contains a NUL byte. The OS would read the name only
        // up to it, so "index.html\0.txt" would open index.html. The request
        // parser already refuses "%00" in a path; this guards callers that
        // build a request some other way.
        if (segment.find('\0') != std::string_view::npos) {
            return Response::error(Status::NotFound);
        }
        path /= segment;
    }

    // Then resolve symbolic links and make sure the target is still inside the root.
    const auto resolved = resolve(path, root_);
    if (const Status* status = std::get_if<Status>(&resolved)) {
        return Response::error(*status);
    }
    const auto& target = std::get<fs::path>(resolved);

    std::error_code ec;
    const fs::file_status status = fs::status(target, ec);
    if (fs::is_directory(status)) {
        return serve_directory(request, target, has_trailing_slash);
    }
    // "file.txt/" names a directory that doesn't exist; devices, sockets and
    // FIFOs are never served.
    if (has_trailing_slash || !fs::is_regular_file(status)) {
        return Response::error(Status::NotFound);
    }
    return serve_file(request, target);
}

Response StaticFiles::serve_directory(const Request& request, const fs::path& directory,
                                      bool has_trailing_slash) const {
    if (!has_trailing_slash) {
        // "//host/" in a Location is another host to a browser, so a path
        // such as "//example.com" (served as the directory "example.com")
        // must not redirect there. Leading slashes collapse to one.
        std::string_view path = request.path;
        while (path.starts_with("//")) {
            path.remove_prefix(1);
        }
        std::string location = percent_encode_path(std::string{path} + "/");
        if (!request.query.empty()) {
            location += "?" + request.query;
        }
        return redirect(Status::MovedPermanently, std::move(location));
    }

    // The index file may itself be a symbolic link, so it is checked too.
    const auto index = resolve(directory / options_.index_file, root_);
    if (const Status* status = std::get_if<Status>(&index)) {
        if (*status == Status::NotFound && options_.directory_listing) {
            return list_directory(request, directory);
        }
        return Response::error(*status);
    }
    const auto& index_path = std::get<fs::path>(index);
    if (!fs::is_regular_file(index_path)) {
        return Response::error(Status::NotFound);
    }
    return serve_file(request, index_path);
}

Response StaticFiles::list_directory(const Request& request, const fs::path& directory) const {
    std::vector<ListingEntry> entries;
    bool truncated = false;

    std::error_code ec;
    fs::directory_iterator it{directory, ec};
    if (ec) {
        return Response::error(ec == std::errc::permission_denied ? Status::Forbidden
                                                                  : Status::NotFound);
    }
    for (; it != fs::directory_iterator{}; it.increment(ec)) {
        if (ec) {
            break; // A partial listing beats none; the rest can't be read.
        }
        auto entry = listing_entry(it->path(), root_, options_.serve_hidden);
        if (!entry) {
            continue;
        }
        if (entries.size() == options_.max_listing_entries) {
            truncated = true;
            break;
        }
        entries.push_back(std::move(*entry));
    }
    // Directories first, then by name. (Byte order: it is stable and needs
    // no locale.)
    std::ranges::sort(entries, {}, [](const ListingEntry& e) {
        return std::pair{!e.is_directory, std::string_view{e.name}};
    });

    Response response = Response::html(
        Status::Ok, listing_page(request.path, entries, truncated, options_.max_listing_entries));
    response.headers.set("X-Content-Type-Options", "nosniff");
    // Defense in depth: names are escaped, but if that ever failed, the
    // page still couldn't run a script or load anything.
    response.headers.set("Content-Security-Policy",
                         "default-src 'none'; style-src 'unsafe-inline'");
    return response;
}

Response StaticFiles::serve_file(const Request& request, const fs::path& file) const {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        return Response::error(Status::NotFound);
    }
    if (size > options_.max_file_size) {
        return Response::error(Status::InternalServerError);
    }

    // Validators come from the file's metadata, so a conditional request
    // that ends in 304 never reads the file.
    const Validators current = validators(file, size);
    const auto set_validators = [&current](Response& response) {
        if (current.etag) {
            response.headers.set("ETag", current.etag->to_string());
        }
        if (current.last_modified) {
            response.headers.set("Last-Modified", format_http_date(*current.last_modified));
        }
    };
    switch (evaluate_preconditions(request, current)) {
    case Precondition::NotModified: {
        // A 304 carries the validators a 200 would have, and no body.
        Response response{.status = Status::NotModified, .headers = {}, .body = {}};
        set_validators(response);
        return response;
    }
    case Precondition::Failed:
        return Response::error(Status::PreconditionFailed);
    case Precondition::Proceed:
        break;
    }

    // Part of the file, if the client asked for a part and may have it.
    const RangeAnswer range = evaluate_range(request, size, current);
    if (std::holds_alternative<RangeNotSatisfiable>(range)) {
        Response response = Response::error(Status::RangeNotSatisfiable);
        response.headers.set("Content-Range", std::format("bytes */{}", size));
        response.headers.set("Accept-Ranges", "bytes");
        return response;
    }
    const ByteRange* part = std::get_if<ByteRange>(&range);
    const std::uintmax_t offset = part != nullptr ? part->first : 0;
    const std::uintmax_t length = part != nullptr ? part->length() : size;

    auto in = std::make_shared<std::ifstream>(file, std::ios::binary);
    if (!*in) {
        return Response::error(Status::Forbidden); // It exists, so most likely permissions.
    }
    if (offset > 0 && !in->seekg(static_cast<std::streamoff>(offset))) {
        return Response::error(Status::InternalServerError);
    }
    const Status status = part != nullptr ? Status::PartialContent : Status::Ok;
    std::string content_type{mime_type(file.filename().string())};
    Response response;
    if (length <= file_piece_size) {
        // Small files, most of a typical site, are read whole: one read,
        // one write, and a Content-Length the compression middleware can
        // judge by.
        std::string body(static_cast<std::size_t>(length), '\0');
        in->read(body.data(), static_cast<std::streamsize>(length));
        if (std::cmp_not_equal(in->gcount(), length)) {
            return Response::error(Status::InternalServerError); // It changed while being read.
        }
        response = Response{.status = status, .headers = {}, .body = std::move(body)};
        response.headers.set("Content-Type", std::move(content_type));
    } else {
        // Larger ones are streamed a piece at a time, so memory per
        // response stays at one piece, whatever the file's size. A response
        // to HEAD, or one abandoned early, reads no more than it sent.
        response = Response::streaming(status, std::move(content_type),
                                       read_pieces(std::move(in), length), length);
    }
    if (part != nullptr) {
        response.headers.set("Content-Range", part->content_range(size));
    }
    response.headers.set("Accept-Ranges", "bytes");
    response.headers.set("X-Content-Type-Options", "nosniff");
    set_validators(response);
    return response;
}

} // namespace http
