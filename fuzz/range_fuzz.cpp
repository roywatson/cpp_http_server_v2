// Fuzzes the Range header parser, with properties that must hold for any
// input.
//
// Input: the first byte picks the representation's size; the rest is the
// Range header's value.

#include "check.hpp"

#include "http/range.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <span>
#include <string_view>
#include <variant>

namespace {

using http::fuzz::check;

constexpr std::array<std::uint64_t, 6> sizes{
    1, 7, 1000, 65536, std::uint64_t{1} << 40U, std::numeric_limits<std::uint64_t>::max()};

} // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span input{data, size};
    if (input.empty()) {
        return 0;
    }
    const std::uint64_t length = sizes.at(input.front() % sizes.size());
    const auto rest = input.subspan(1);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as chars
    const std::string_view value{reinterpret_cast<const char*>(rest.data()), rest.size()};

    const http::RangeAnswer answer = http::parse_range(value, length);

    if (const auto* range = std::get_if<http::ByteRange>(&answer)) {
        // A range lies within the representation, and asks for something.
        check(range->first <= range->last, "a range's first byte is no later than its last");
        check(range->last < length, "a range ends within the representation");
        check(range->length() >= 1, "a range is at least one byte long");
        // Written out plainly, it parses back to itself.
        const auto again =
            http::parse_range(std::format("bytes={}-{}", range->first, range->last), length);
        check(again == answer, "a range parses back to itself");
    }

    // A representation that is shorter can't satisfy what a longer one
    // couldn't: no range-spec starts nearer the beginning when it shrinks.
    if (std::holds_alternative<http::RangeNotSatisfiable>(answer) && length > 1) {
        check(std::holds_alternative<http::RangeNotSatisfiable>(
                  http::parse_range(value, length / 2)),
              "what is unsatisfiable stays so for a shorter representation");
    }
    return 0;
}
