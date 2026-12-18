#include "http/http_date.hpp"

#include "ascii.hpp"
#include "current_date.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <format>
#include <iterator>
#include <string>
#include <string_view>

namespace http {

namespace chrono = std::chrono;

namespace {

constexpr std::array<std::string_view, 7> day_names{"Mon", "Tue", "Wed", "Thu",
                                                    "Fri", "Sat", "Sun"};
constexpr std::array<std::string_view, 7> long_day_names{
    "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
constexpr std::array<std::string_view, 12> month_names{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

/// Reads the fixed-layout fields of an HTTP-date from left to right. Each
/// method consumes what it matched and reports whether it matched; a failed
/// date is simply abandoned, so a partial match needs no undoing.
class Scanner {
public:
    explicit Scanner(std::string_view text) noexcept
        : rest_{text} {}

    [[nodiscard]] bool literal(std::string_view expected) noexcept {
        if (!rest_.starts_with(expected)) {
            return false;
        }
        rest_.remove_prefix(expected.size());
        return true;
    }

    /// Exactly `count` decimal digits.
    [[nodiscard]] std::optional<int> digits(std::size_t count) noexcept {
        if (rest_.size() < count) {
            return std::nullopt;
        }
        int value = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const char c = rest_[i];
            if (!detail::is_digit(c)) {
                return std::nullopt;
            }
            value = (value * 10) + (c - '0');
        }
        rest_.remove_prefix(count);
        return value;
    }

    /// One of `names`; returns its index.
    template <std::size_t N>
    [[nodiscard]] std::optional<std::size_t>
    one_of(const std::array<std::string_view, N>& names) noexcept {
        const auto found = std::ranges::find_if(
            names, [this](std::string_view name) { return rest_.starts_with(name); });
        if (found == names.end()) {
            return std::nullopt;
        }
        rest_.remove_prefix(found->size());
        return static_cast<std::size_t>(std::distance(names.begin(), found));
    }

    [[nodiscard]] std::optional<unsigned> month() noexcept {
        const auto index = one_of(month_names);
        return index ? std::optional{static_cast<unsigned>(*index) + 1} : std::nullopt;
    }

    [[nodiscard]] bool done() const noexcept { return rest_.empty(); }

private:
    std::string_view rest_;
};

struct TimeOfDay {
    int hours = 0;
    int minutes = 0;
    int seconds = 0;
};

/// "HH:MM:SS", all in range.
[[nodiscard]] std::optional<TimeOfDay> time_of_day(Scanner& in) noexcept {
    const auto hours = in.digits(2);
    if (!hours || *hours > 23 || !in.literal(":")) {
        return std::nullopt;
    }
    const auto minutes = in.digits(2);
    if (!minutes || *minutes > 59 || !in.literal(":")) {
        return std::nullopt;
    }
    const auto seconds = in.digits(2);
    if (!seconds || *seconds > 59) {
        return std::nullopt;
    }
    return TimeOfDay{.hours = *hours, .minutes = *minutes, .seconds = *seconds};
}

[[nodiscard]] std::optional<chrono::sys_seconds> make_time(int year, unsigned month, int day,
                                                           TimeOfDay time) noexcept {
    const chrono::year_month_day date{chrono::year{year}, chrono::month{month},
                                      chrono::day{static_cast<unsigned>(day)}};
    if (!date.ok()) {
        return std::nullopt;
    }
    return chrono::sys_days{date} + chrono::hours{time.hours} + chrono::minutes{time.minutes} +
           chrono::seconds{time.seconds};
}

/// Sun, 06 Nov 1994 08:49:37 GMT
[[nodiscard]] std::optional<chrono::sys_seconds> parse_imf_fixdate(std::string_view text) {
    Scanner in{text};
    if (!in.one_of(day_names) || !in.literal(", ")) {
        return std::nullopt;
    }
    const auto day = in.digits(2);
    if (!day || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto month = in.month();
    if (!month || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto year = in.digits(4);
    if (!year || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto time = time_of_day(in);
    if (!time || !in.literal(" GMT") || !in.done()) {
        return std::nullopt;
    }
    return make_time(*year, *month, *day, *time);
}

/// The year a two-digit year stands for: in this century, unless that is
/// more than 50 years ahead, in which case the previous century.
[[nodiscard]] int expand_two_digit_year(int two_digits) {
    const chrono::year_month_day today{chrono::floor<chrono::days>(chrono::system_clock::now())};
    const int this_year = static_cast<int>(today.year());
    const int year = (this_year - (this_year % 100)) + two_digits;
    return year > this_year + 50 ? year - 100 : year;
}

/// Sunday, 06-Nov-94 08:49:37 GMT
[[nodiscard]] std::optional<chrono::sys_seconds> parse_rfc850_date(std::string_view text) {
    Scanner in{text};
    if (!in.one_of(long_day_names) || !in.literal(", ")) {
        return std::nullopt;
    }
    const auto day = in.digits(2);
    if (!day || !in.literal("-")) {
        return std::nullopt;
    }
    const auto month = in.month();
    if (!month || !in.literal("-")) {
        return std::nullopt;
    }
    const auto year = in.digits(2);
    if (!year || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto time = time_of_day(in);
    if (!time || !in.literal(" GMT") || !in.done()) {
        return std::nullopt;
    }
    return make_time(expand_two_digit_year(*year), *month, *day, *time);
}

/// Sun Nov  6 08:49:37 1994 (the day is padded with a space, not a zero)
[[nodiscard]] std::optional<chrono::sys_seconds> parse_asctime_date(std::string_view text) {
    Scanner in{text};
    if (!in.one_of(day_names) || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto month = in.month();
    if (!month || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto day = in.literal(" ") ? in.digits(1) : in.digits(2);
    if (!day || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto time = time_of_day(in);
    if (!time || !in.literal(" ")) {
        return std::nullopt;
    }
    const auto year = in.digits(4);
    if (!year || !in.done()) {
        return std::nullopt;
    }
    return make_time(*year, *month, *day, *time);
}

} // namespace

std::string format_http_date(chrono::sys_seconds time) {
    // std::format's chrono specifiers use the "C" locale unless 'L' is given,
    // so day and month names are always English, as HTTP requires.
    return std::format("{:%a, %d %b %Y %H:%M:%S} GMT", time);
}

std::string format_http_date(chrono::system_clock::time_point time) {
    return format_http_date(chrono::floor<chrono::seconds>(time));
}

namespace detail {

std::string_view current_http_date() {
    thread_local chrono::sys_seconds formatted_for{};
    thread_local std::string date;
    const auto now = chrono::floor<chrono::seconds>(chrono::system_clock::now());
    if (now != formatted_for || date.empty()) {
        date = format_http_date(now);
        formatted_for = now;
    }
    return date;
}

} // namespace detail

std::optional<chrono::sys_seconds> parse_http_date(std::string_view text) {
    text = detail::trim_ows(text);
    if (auto time = parse_imf_fixdate(text)) {
        return time;
    }
    if (auto time = parse_rfc850_date(text)) {
        return time;
    }
    return parse_asctime_date(text);
}

} // namespace http
