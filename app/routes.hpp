#pragma once

#include "http/logger.hpp"
#include "http/request.hpp"
#include "http/response.hpp"
#include "http/router.hpp"
#include "options.hpp"

#include <cstddef>

namespace app {

/// The most lines /count/{count} will produce.
inline constexpr std::size_t max_count_lines = 1'000'000;

/// Describes the request back to the client, which is handy with curl.
[[nodiscard]] http::Response echo(const http::Request& request);

/// Streams `count` numbered lines, produced one at a time while they are
/// sent: chunked to HTTP/1.1 clients, ended by closing for HTTP/1.0. Answers
/// 404 unless the count is a decimal number up to max_count_lines.
[[nodiscard]] http::Response count_lines(const http::Request& request,
                                         const http::PathParams& params);

/// The app's routes and middleware, as configured by `options`: /hello/{name},
/// /echo, /count/{count}, and static files from `options.root` if it is a
/// directory. Logs what it sets up to `log`.
[[nodiscard]] http::Router make_router(const Options& options, http::Logger& log);

} // namespace app
