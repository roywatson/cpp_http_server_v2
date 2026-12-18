#include "routes.hpp"

#include "http/middleware.hpp"
#include "http/static_files.hpp"
#include "http/url.hpp"

#include <charconv>
#include <filesystem>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace app {

http::Response echo(const http::Request& request) {
    std::string out = std::format("{} {} {}\n", http::to_string(request.method), request.path,
                                  http::to_string(request.version));
    const auto sink = std::back_inserter(out);

    if (const auto params = http::parse_query(request.query); params && !params->empty()) {
        out += "\nquery:\n";
        for (const auto& [name, value] : *params) {
            std::format_to(sink, "  {} = {}\n", name, value);
        }
    }
    out += "\nheaders:\n";
    for (const auto& [name, value] : request.headers) {
        std::format_to(sink, "  {}: {}\n", name, value);
    }
    if (!request.body.empty()) {
        std::format_to(sink, "\nbody ({} bytes):\n{}\n", request.body.size(), request.body);
    }
    if (!request.trailers.empty()) {
        out += "\ntrailers:\n";
        for (const auto& [name, value] : request.trailers) {
            std::format_to(sink, "  {}: {}\n", name, value);
        }
    }
    return http::Response::text(http::Status::Ok, std::move(out));
}

http::Response count_lines(const http::Request& /*request*/, const http::PathParams& params) {
    const std::string_view text = params.get("count").value_or("");
    std::size_t count = 0;
    const char* const last = std::to_address(text.end());
    const auto [end, ec] = std::from_chars(std::to_address(text.begin()), last, count);
    if (ec != std::errc{} || end != last || count > max_count_lines) {
        return http::Response::text(http::Status::NotFound,
                                    std::format("expected a count up to {}\n", max_count_lines));
    }
    return http::Response::streaming(
        http::Status::Ok, "text/plain; charset=utf-8",
        [count, line = std::size_t{0}]() mutable -> std::optional<std::string> {
            if (line == count) {
                return std::nullopt;
            }
            return std::format("line {} of {}\n", ++line, count);
        });
}

http::Router make_router(const Options& options, http::Logger& log) {
    http::Router router;

    // Middleware wraps every request, in the order added: timing outermost,
    // so it includes the other layers, compression among them.
    router.use(http::server_timing());
    if (options.compression) {
        router.use(http::compression());
    }
    if (!options.cors_origins.empty()) {
        router.use(http::cors({
            .allowed_origins = options.cors_origins,
            .allowed_methods = {http::Method::Get, http::Method::Head, http::Method::Post},
            .allowed_headers = {"Content-Type"},
            .exposed_headers = {"ETag", "Server-Timing"},
        }));
        log.info("allowing cross-origin requests from {}", options.cors_origins.size() == 1
                                                               ? options.cors_origins.front()
                                                               : "several origins");
    }

    router.get("/hello/{name}", [](const http::Request&, const http::PathParams& params) {
        return http::Response::text(http::Status::Ok,
                                    std::format("Hello, {}!\n", params.get("name").value_or("")));
    });

    router.get("/echo", echo);
    router.post("/echo", echo);
    router.get("/count/{count}", count_lines);

    // Everything else comes from the document root. The routes above are more
    // specific than the catch-all, so they take precedence.
    if (std::filesystem::is_directory(options.root)) {
        http::StaticFiles files{options.root, {.directory_listing = options.directory_listing}};
        log.info("serving files from {}", files.root().string());
        router.get("/{path...}", std::move(files));
    } else {
        log.warning("'{}' is not a directory, so no static files are served",
                    options.root.string());
    }

    return router;
}

} // namespace app
