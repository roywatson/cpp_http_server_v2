#pragma once

#include <string_view>

namespace http::detail {

/// The current time as an HTTP date, for the Date header of a response.
/// Formatted at most once a second per thread: formatting goes through
/// strftime, which takes a process-wide lock, and with one call per
/// response the event loops' threads queued on it.
[[nodiscard]] std::string_view current_http_date();

} // namespace http::detail
