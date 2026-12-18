#pragma once

// Private ASCII helpers for HTTP's case-insensitive, byte-oriented grammar.
// Unlike <cctype>, these don't depend on the locale.

#include <algorithm>
#include <string_view>
#include <utility>

namespace http::detail {

[[nodiscard]] constexpr char to_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

[[nodiscard]] constexpr bool iequals(std::string_view a, std::string_view b) noexcept {
    return std::ranges::equal(a, b, {}, to_lower, to_lower);
}

[[nodiscard]] constexpr bool is_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_alpha(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

/// RFC 9110 `tchar`: the characters allowed in tokens such as methods and
/// header names.
[[nodiscard]] constexpr bool is_tchar(char c) noexcept {
    constexpr std::string_view symbols = "!#$%&'*+-.^_`|~";
    return is_alpha(c) || is_digit(c) || symbols.find(c) != std::string_view::npos;
}

[[nodiscard]] constexpr bool is_token(std::string_view s) noexcept {
    return !s.empty() && std::ranges::all_of(s, is_tchar);
}

/// Characters allowed in a header value: tab, space, visible ASCII and
/// obs-text (bytes 0x80 and up). This rejects CR, LF, NUL and other controls.
[[nodiscard]] constexpr bool is_field_value_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return c == '\t' || (u >= 0x20 && u != 0x7F);
}

/// Characters allowed in a request-target: visible ASCII, minus '#' (a
/// fragment is never sent to the server).
[[nodiscard]] constexpr bool is_target_char(char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return u >= 0x21 && u <= 0x7E && c != '#';
}

/// Whether `authority` is a plausible host[:port], as in an absolute-form
/// target or HTTP/2's :authority: not empty, no userinfo ("user@", which
/// RFC 9110 deprecates for http and which can disguise the real host), and
/// only the characters a host, IP literal or port can contain.
[[nodiscard]] constexpr bool valid_authority(std::string_view authority) noexcept {
    constexpr std::string_view allowed = "-._~!$&'()*+,;=:[]%";
    return !authority.empty() && std::ranges::all_of(authority, [&](char c) {
        return is_alpha(c) || is_digit(c) || allowed.find(c) != std::string_view::npos;
    });
}

/// Removes optional whitespace (spaces and tabs) from both ends.
[[nodiscard]] constexpr std::string_view trim_ows(std::string_view s) noexcept {
    constexpr std::string_view ows = " \t";
    const auto first = s.find_first_not_of(ows);
    if (first == std::string_view::npos) {
        return {};
    }
    s.remove_prefix(first);
    s.remove_suffix(s.size() - 1 - s.find_last_not_of(ows));
    return s;
}

/// Splits `s` at the first `delimiter` into {before, after}, dropping the
/// delimiter itself. If `delimiter` isn't present, returns {s, ""}.
[[nodiscard]] constexpr std::pair<std::string_view, std::string_view>
split_once(std::string_view s, char delimiter) noexcept {
    const auto pos = s.find(delimiter);
    if (pos == std::string_view::npos) {
        return {s, {}};
    }
    std::string_view before = s;
    before.remove_suffix(s.size() - pos);
    std::string_view after = s;
    after.remove_prefix(pos + 1);
    return {before, after};
}

} // namespace http::detail
