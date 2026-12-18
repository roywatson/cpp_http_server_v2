#include "http/request.hpp"

#include "ascii.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace http {

using detail::iequals;
using detail::split_once;
using detail::trim_ows;

namespace {

constexpr std::array<std::pair<Method, std::string_view>, 7> method_names{{
    {Method::Get, "GET"},
    {Method::Head, "HEAD"},
    {Method::Post, "POST"},
    {Method::Put, "PUT"},
    {Method::Delete, "DELETE"},
    {Method::Patch, "PATCH"},
    {Method::Options, "OPTIONS"},
}};

/// Whether the comma-separated `list` contains `token`, compared case-insensitively.
[[nodiscard]] bool list_contains(std::string_view list, std::string_view token) noexcept {
    while (!list.empty()) {
        const auto [item, rest] = split_once(list, ',');
        if (iequals(trim_ows(item), token)) {
            return true;
        }
        list = rest;
    }
    return false;
}

} // namespace

std::string_view to_string(Method method) noexcept {
    for (const auto& [value, name] : method_names) {
        if (value == method) {
            return name;
        }
    }
    return "UNKNOWN";
}

std::optional<Method> parse_method(std::string_view name) noexcept {
    for (const auto& [value, method_name] : method_names) {
        if (method_name == name) {
            return value;
        }
    }
    return std::nullopt;
}

std::string_view to_string(Version version) noexcept {
    switch (version) {
    case Version::Http10:
        return "HTTP/1.0";
    case Version::Http11:
        return "HTTP/1.1";
    case Version::Http2:
        return "HTTP/2";
    }
    return "HTTP/?";
}

bool Request::keep_alive() const noexcept {
    // A list may be split over several field lines, so every Connection
    // field counts. "close" wins over "keep-alive".
    const auto connection_has = [this](std::string_view token) {
        return std::ranges::any_of(headers, [token](const HeaderField& field) {
            return iequals(field.name, "Connection") && list_contains(field.value, token);
        });
    };
    if (version == Version::Http2) {
        return true;
    }
    if (connection_has("close")) {
        return false;
    }
    return version == Version::Http11 || connection_has("keep-alive");
}

} // namespace http
