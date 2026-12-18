#include "http/range.hpp"

#include "ascii.hpp"
#include "http/http_date.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <memory>
#include <optional>
#include <system_error>

namespace http {

namespace {

using detail::iequals;
using detail::split_once;
using detail::trim_ows;

/// More elements than this make the whole header ignored: no client needs
/// them, and they would only cost time to parse.
constexpr int max_range_specs = 100;

/// 1*DIGIT, without overflow.
[[nodiscard]] std::optional<std::uint64_t> parse_position(std::string_view text) noexcept {
    if (text.empty() || !std::ranges::all_of(text, detail::is_digit)) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const char* const first = std::to_address(text.begin());
    const char* const last = std::to_address(text.end());
    const auto [end, ec] = std::from_chars(first, last, value);
    if (ec != std::errc{} || end != last) {
        return std::nullopt;
    }
    return value;
}

/// One range-spec: what it asks for, or nullopt if it is malformed.
/// `satisfiable` says whether it overlaps a representation of `size` bytes.
struct Spec {
    ByteRange range;
    bool satisfiable = false;
};

[[nodiscard]] std::optional<Spec> parse_spec(std::string_view text, std::uint64_t size) {
    const auto dash = text.find('-');
    if (dash == std::string_view::npos) {
        return std::nullopt;
    }
    const std::string_view first_text = text.substr(0, dash);
    const std::string_view last_text = text.substr(dash + 1);

    if (first_text.empty()) { // suffix-range: "-N", the last N bytes.
        const auto suffix = parse_position(last_text);
        if (!suffix) {
            return std::nullopt;
        }
        if (*suffix == 0) {
            return Spec{}; // Valid, but asks for nothing.
        }
        const std::uint64_t length = std::min(*suffix, size);
        return Spec{.range = {.first = size - length, .last = size - 1}, .satisfiable = true};
    }

    const auto first = parse_position(first_text);
    if (!first) {
        return std::nullopt;
    }
    std::uint64_t last = size - 1; // "N-": from N to the end.
    if (!last_text.empty()) {
        const auto parsed = parse_position(last_text);
        if (!parsed || *parsed < *first) {
            return std::nullopt; // RFC 9110: last-pos below first-pos is invalid.
        }
        last = std::min(*parsed, size - 1);
    }
    if (*first >= size) {
        return Spec{}; // Starts past the end.
    }
    return Spec{.range = {.first = *first, .last = last}, .satisfiable = true};
}

} // namespace

std::string ByteRange::content_range(std::uint64_t size) const {
    return std::format("bytes {}-{}/{}", first, last, size);
}

RangeAnswer parse_range(std::string_view value, std::uint64_t size) {
    const auto [unit, set] = split_once(trim_ows(value), '=');
    if (!iequals(unit, "bytes") || size == 0) {
        // An empty representation has no bytes to range over; sending it
        // whole (an empty 200) is simpler than RFC 9110's special case.
        return WholeRepresentation{};
    }

    std::optional<ByteRange> chosen;
    int satisfiable = 0;
    int specs = 0;
    for (std::string_view rest = set; !rest.empty();) {
        const auto [item, tail] = split_once(rest, ',');
        rest = tail;
        const std::string_view element = trim_ows(item);
        if (element.empty()) {
            continue; // A list may contain empty elements.
        }
        const auto spec = parse_spec(element, size);
        if (!spec || ++specs > max_range_specs) {
            return WholeRepresentation{}; // Invalid: ignore the header.
        }
        if (spec->satisfiable) {
            ++satisfiable;
            chosen = spec->range;
        }
    }
    if (specs == 0 || satisfiable > 1) {
        // "bytes=" asks for nothing; several ranges would need a
        // multipart/byteranges body.
        return WholeRepresentation{};
    }
    if (!chosen) {
        return RangeNotSatisfiable{};
    }
    return *chosen;
}

RangeAnswer evaluate_range(const Request& request, std::uint64_t size, const Validators& current) {
    const auto value = request.headers.get("Range");
    if (request.method != Method::Get || !value || request.headers.count("Range") != 1) {
        return WholeRepresentation{}; // Only GET; Range can't be repeated.
    }
    if (const auto if_range = request.headers.get("If-Range")) {
        const std::string_view validator = trim_ows(*if_range);
        bool current_copy = false;
        if (validator.starts_with('"') || validator.starts_with("W/")) {
            // A weak tag never matches: its bytes may differ.
            const auto tag = EntityTag::parse(validator);
            current_copy = tag && current.etag && strong_match(*tag, *current.etag);
        } else {
            const auto date = parse_http_date(validator);
            current_copy = date && current.last_modified && *date == *current.last_modified;
        }
        if (!current_copy) {
            return WholeRepresentation{}; // The client's copy is stale: send it all.
        }
    }
    return parse_range(*value, size);
}

} // namespace http
