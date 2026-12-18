#include "http/hpack.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace http::hpack {

namespace {

struct HuffmanCode {
    std::uint32_t code; ///< In the low `bits` bits.
    std::uint8_t bits;
};

struct StaticEntry {
    std::string_view name;
    std::string_view value;
};

// clang-format off
// Generated from RFC 7541, Appendix B: {code, bits} for symbols 0-255 and EOS.
// Brace pairs, as generated: 257 designated initializers wouldn't read better.
// NOLINTBEGIN(modernize-use-designated-initializers)
constexpr std::array<HuffmanCode, 257> huffman_codes{{
    {0x1ff8, 13},
    {0x7fffd8, 23},
    {0xfffffe2, 28},
    {0xfffffe3, 28},
    {0xfffffe4, 28},
    {0xfffffe5, 28},
    {0xfffffe6, 28},
    {0xfffffe7, 28},
    {0xfffffe8, 28},
    {0xffffea, 24},
    {0x3ffffffc, 30},
    {0xfffffe9, 28},
    {0xfffffea, 28},
    {0x3ffffffd, 30},
    {0xfffffeb, 28},
    {0xfffffec, 28},
    {0xfffffed, 28},
    {0xfffffee, 28},
    {0xfffffef, 28},
    {0xffffff0, 28},
    {0xffffff1, 28},
    {0xffffff2, 28},
    {0x3ffffffe, 30},
    {0xffffff3, 28},
    {0xffffff4, 28},
    {0xffffff5, 28},
    {0xffffff6, 28},
    {0xffffff7, 28},
    {0xffffff8, 28},
    {0xffffff9, 28},
    {0xffffffa, 28},
    {0xffffffb, 28},
    {0x14, 6},
    {0x3f8, 10},
    {0x3f9, 10},
    {0xffa, 12},
    {0x1ff9, 13},
    {0x15, 6},
    {0xf8, 8},
    {0x7fa, 11},
    {0x3fa, 10},
    {0x3fb, 10},
    {0xf9, 8},
    {0x7fb, 11},
    {0xfa, 8},
    {0x16, 6},
    {0x17, 6},
    {0x18, 6},
    {0x0, 5},
    {0x1, 5},
    {0x2, 5},
    {0x19, 6},
    {0x1a, 6},
    {0x1b, 6},
    {0x1c, 6},
    {0x1d, 6},
    {0x1e, 6},
    {0x1f, 6},
    {0x5c, 7},
    {0xfb, 8},
    {0x7ffc, 15},
    {0x20, 6},
    {0xffb, 12},
    {0x3fc, 10},
    {0x1ffa, 13},
    {0x21, 6},
    {0x5d, 7},
    {0x5e, 7},
    {0x5f, 7},
    {0x60, 7},
    {0x61, 7},
    {0x62, 7},
    {0x63, 7},
    {0x64, 7},
    {0x65, 7},
    {0x66, 7},
    {0x67, 7},
    {0x68, 7},
    {0x69, 7},
    {0x6a, 7},
    {0x6b, 7},
    {0x6c, 7},
    {0x6d, 7},
    {0x6e, 7},
    {0x6f, 7},
    {0x70, 7},
    {0x71, 7},
    {0x72, 7},
    {0xfc, 8},
    {0x73, 7},
    {0xfd, 8},
    {0x1ffb, 13},
    {0x7fff0, 19},
    {0x1ffc, 13},
    {0x3ffc, 14},
    {0x22, 6},
    {0x7ffd, 15},
    {0x3, 5},
    {0x23, 6},
    {0x4, 5},
    {0x24, 6},
    {0x5, 5},
    {0x25, 6},
    {0x26, 6},
    {0x27, 6},
    {0x6, 5},
    {0x74, 7},
    {0x75, 7},
    {0x28, 6},
    {0x29, 6},
    {0x2a, 6},
    {0x7, 5},
    {0x2b, 6},
    {0x76, 7},
    {0x2c, 6},
    {0x8, 5},
    {0x9, 5},
    {0x2d, 6},
    {0x77, 7},
    {0x78, 7},
    {0x79, 7},
    {0x7a, 7},
    {0x7b, 7},
    {0x7ffe, 15},
    {0x7fc, 11},
    {0x3ffd, 14},
    {0x1ffd, 13},
    {0xffffffc, 28},
    {0xfffe6, 20},
    {0x3fffd2, 22},
    {0xfffe7, 20},
    {0xfffe8, 20},
    {0x3fffd3, 22},
    {0x3fffd4, 22},
    {0x3fffd5, 22},
    {0x7fffd9, 23},
    {0x3fffd6, 22},
    {0x7fffda, 23},
    {0x7fffdb, 23},
    {0x7fffdc, 23},
    {0x7fffdd, 23},
    {0x7fffde, 23},
    {0xffffeb, 24},
    {0x7fffdf, 23},
    {0xffffec, 24},
    {0xffffed, 24},
    {0x3fffd7, 22},
    {0x7fffe0, 23},
    {0xffffee, 24},
    {0x7fffe1, 23},
    {0x7fffe2, 23},
    {0x7fffe3, 23},
    {0x7fffe4, 23},
    {0x1fffdc, 21},
    {0x3fffd8, 22},
    {0x7fffe5, 23},
    {0x3fffd9, 22},
    {0x7fffe6, 23},
    {0x7fffe7, 23},
    {0xffffef, 24},
    {0x3fffda, 22},
    {0x1fffdd, 21},
    {0xfffe9, 20},
    {0x3fffdb, 22},
    {0x3fffdc, 22},
    {0x7fffe8, 23},
    {0x7fffe9, 23},
    {0x1fffde, 21},
    {0x7fffea, 23},
    {0x3fffdd, 22},
    {0x3fffde, 22},
    {0xfffff0, 24},
    {0x1fffdf, 21},
    {0x3fffdf, 22},
    {0x7fffeb, 23},
    {0x7fffec, 23},
    {0x1fffe0, 21},
    {0x1fffe1, 21},
    {0x3fffe0, 22},
    {0x1fffe2, 21},
    {0x7fffed, 23},
    {0x3fffe1, 22},
    {0x7fffee, 23},
    {0x7fffef, 23},
    {0xfffea, 20},
    {0x3fffe2, 22},
    {0x3fffe3, 22},
    {0x3fffe4, 22},
    {0x7ffff0, 23},
    {0x3fffe5, 22},
    {0x3fffe6, 22},
    {0x7ffff1, 23},
    {0x3ffffe0, 26},
    {0x3ffffe1, 26},
    {0xfffeb, 20},
    {0x7fff1, 19},
    {0x3fffe7, 22},
    {0x7ffff2, 23},
    {0x3fffe8, 22},
    {0x1ffffec, 25},
    {0x3ffffe2, 26},
    {0x3ffffe3, 26},
    {0x3ffffe4, 26},
    {0x7ffffde, 27},
    {0x7ffffdf, 27},
    {0x3ffffe5, 26},
    {0xfffff1, 24},
    {0x1ffffed, 25},
    {0x7fff2, 19},
    {0x1fffe3, 21},
    {0x3ffffe6, 26},
    {0x7ffffe0, 27},
    {0x7ffffe1, 27},
    {0x3ffffe7, 26},
    {0x7ffffe2, 27},
    {0xfffff2, 24},
    {0x1fffe4, 21},
    {0x1fffe5, 21},
    {0x3ffffe8, 26},
    {0x3ffffe9, 26},
    {0xffffffd, 28},
    {0x7ffffe3, 27},
    {0x7ffffe4, 27},
    {0x7ffffe5, 27},
    {0xfffec, 20},
    {0xfffff3, 24},
    {0xfffed, 20},
    {0x1fffe6, 21},
    {0x3fffe9, 22},
    {0x1fffe7, 21},
    {0x1fffe8, 21},
    {0x7ffff3, 23},
    {0x3fffea, 22},
    {0x3fffeb, 22},
    {0x1ffffee, 25},
    {0x1ffffef, 25},
    {0xfffff4, 24},
    {0xfffff5, 24},
    {0x3ffffea, 26},
    {0x7ffff4, 23},
    {0x3ffffeb, 26},
    {0x7ffffe6, 27},
    {0x3ffffec, 26},
    {0x3ffffed, 26},
    {0x7ffffe7, 27},
    {0x7ffffe8, 27},
    {0x7ffffe9, 27},
    {0x7ffffea, 27},
    {0x7ffffeb, 27},
    {0xffffffe, 28},
    {0x7ffffec, 27},
    {0x7ffffed, 27},
    {0x7ffffee, 27},
    {0x7ffffef, 27},
    {0x7fffff0, 27},
    {0x3ffffee, 26},
    {0x3fffffff, 30},
}};
// NOLINTEND(modernize-use-designated-initializers)

// Generated from RFC 7541, Appendix A.
// NOLINTBEGIN(modernize-use-designated-initializers): pairs, as generated
constexpr std::array<StaticEntry, 61> static_table{{
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""},
}};
// NOLINTEND(modernize-use-designated-initializers)
// clang-format on

constexpr int eos = 256;

// ---- Huffman decoding --------------------------------------------------------
//
// A binary tree built from the code table once: each bit of the input picks
// a child, and a leaf is a symbol. A table-driven decoder taking 4 or 8 bits
// at a time would be faster, but header strings are short.

struct HuffmanNode {
    std::array<std::int16_t, 2> child{-1, -1};
    std::int16_t symbol = -1; ///< Set on leaves only.
};

class HuffmanTree {
public:
    HuffmanTree() {
        nodes_.emplace_back(); // The root.
        for (std::size_t symbol = 0; symbol < huffman_codes.size(); ++symbol) {
            const auto [code, bits] = huffman_codes.at(symbol);
            std::size_t node = 0;
            for (int bit = bits - 1; bit >= 0; --bit) {
                const auto branch =
                    static_cast<std::size_t>((code >> static_cast<unsigned>(bit)) & 1U);
                if (nodes_[node].child.at(branch) < 0) {
                    nodes_[node].child.at(branch) = static_cast<std::int16_t>(nodes_.size());
                    nodes_.emplace_back();
                }
                node = static_cast<std::size_t>(nodes_[node].child.at(branch));
            }
            nodes_[node].symbol = static_cast<std::int16_t>(symbol);
        }
    }

    [[nodiscard]] const HuffmanNode& node(std::size_t index) const noexcept {
        return nodes_[index];
    }

private:
    std::vector<HuffmanNode> nodes_;
};

const HuffmanTree& huffman_tree() {
    static const HuffmanTree tree;
    return tree;
}

// ---- Primitive types (RFC 7541, section 5) -----------------------------------

/// Reads a header block from the front.
class Reader {
public:
    explicit Reader(std::string_view data) noexcept
        : data_{data} {}

    [[nodiscard]] bool done() const noexcept { return position_ == data_.size(); }

    [[nodiscard]] std::uint8_t peek() const {
        if (done()) {
            throw Error("header block ends in the middle of a field");
        }
        return static_cast<std::uint8_t>(data_[position_]);
    }

    std::uint8_t next() {
        const std::uint8_t byte = peek();
        ++position_;
        return byte;
    }

    std::string_view take(std::size_t count) {
        if (count > data_.size() - position_) {
            throw Error("header block ends in the middle of a string");
        }
        const std::string_view out = data_.substr(position_, count);
        position_ += count;
        return out;
    }

    /// An integer with an N-bit prefix (section 5.1). Values beyond 2^32
    /// are refused: no legitimate length or index comes near, and the
    /// limit keeps the arithmetic from overflowing. So are encodings with
    /// more continuation bytes than such a value needs, padded with zeros:
    /// they would add nothing, but shift past 64 bits.
    std::uint64_t integer(unsigned prefix_bits) {
        constexpr unsigned max_shift = 28; // Five bytes: 35 bits.
        const std::uint64_t mask = (std::uint64_t{1} << prefix_bits) - 1;
        std::uint64_t value = next() & mask;
        if (value < mask) {
            return value;
        }
        for (unsigned shift = 0;; shift += 7) {
            if (shift > max_shift) {
                throw Error("integer too long in header block");
            }
            const std::uint8_t byte = next();
            value += std::uint64_t{byte & 0x7FU} << shift;
            if (value > std::numeric_limits<std::uint32_t>::max()) {
                throw Error("integer too large in header block");
            }
            if ((byte & 0x80U) == 0) {
                return value;
            }
        }
    }

    /// A string literal (section 5.2), Huffman-coded or not.
    std::string string() {
        const bool huffman = (peek() & 0x80U) != 0;
        const std::string_view raw = take(integer(7));
        if (!huffman) {
            return std::string{raw};
        }
        std::optional<std::string> decoded = huffman_decode(raw);
        if (!decoded) {
            throw Error("invalid Huffman code in header block");
        }
        return std::move(*decoded);
    }

private:
    std::string_view data_;
    std::size_t position_ = 0;
};

/// Appends an integer with an N-bit prefix; `first` holds the
/// representation's flag bits above the prefix.
void write_integer(std::string& out, std::uint8_t first, unsigned prefix_bits,
                   std::uint64_t value) {
    const std::uint64_t mask = (std::uint64_t{1} << prefix_bits) - 1;
    if (value < mask) {
        out.push_back(static_cast<char>(first | value));
        return;
    }
    out.push_back(static_cast<char>(first | mask));
    value -= mask;
    while (value >= 0x80) {
        out.push_back(static_cast<char>((value & 0x7FU) | 0x80U));
        value >>= 7U;
    }
    out.push_back(static_cast<char>(value));
}

/// Appends a string literal, Huffman-coded if that is shorter.
void write_string(std::string& out, std::string_view text) {
    const std::size_t coded = huffman_encoded_size(text);
    if (coded < text.size()) {
        write_integer(out, 0x80, 7, coded);
        out += huffman_encode(text);
    } else {
        write_integer(out, 0x00, 7, text.size());
        out += text;
    }
}

// ---- Choosing a representation ------------------------------------------------

enum class Indexing : std::uint8_t {
    Incremental, ///< Add to the dynamic table.
    Without,     ///< Don't.
    Never,       ///< Don't, and tell intermediaries not to either.
};

[[nodiscard]] Indexing indexing_for(std::string_view name) noexcept {
    constexpr std::array never{std::string_view{"authorization"},
                               std::string_view{"proxy-authorization"}, std::string_view{"cookie"},
                               std::string_view{"set-cookie"}};
    constexpr std::array changing{
        std::string_view{"content-length"}, std::string_view{"date"},
        std::string_view{"etag"},           std::string_view{"last-modified"},
        std::string_view{"content-range"},  std::string_view{"expires"},
        std::string_view{"location"},       std::string_view{"server-timing"},
    };
    if (std::ranges::find(never, name) != never.end()) {
        return Indexing::Never;
    }
    if (std::ranges::find(changing, name) != changing.end()) {
        return Indexing::Without;
    }
    return Indexing::Incremental;
}

} // namespace

// ---- Huffman ---------------------------------------------------------------------

std::size_t huffman_encoded_size(std::string_view text) {
    std::size_t bits = 0;
    for (const char c : text) {
        bits += huffman_codes.at(static_cast<unsigned char>(c)).bits;
    }
    return (bits + 7) / 8;
}

std::string huffman_encode(std::string_view text) {
    std::string out;
    out.reserve(huffman_encoded_size(text));
    std::uint64_t pending = 0; // Bits not yet written, in the low `count` bits.
    unsigned count = 0;
    for (const char c : text) {
        const auto [code, bits] = huffman_codes.at(static_cast<unsigned char>(c));
        pending = (pending << bits) | code;
        count += bits;
        while (count >= 8) {
            count -= 8;
            out.push_back(static_cast<char>((pending >> count) & 0xFFU));
        }
    }
    if (count > 0) {
        // Pad with the most significant bits of EOS: all ones.
        const unsigned padding = 8 - count;
        out.push_back(static_cast<char>(((pending << padding) | ((1U << padding) - 1)) & 0xFFU));
    }
    return out;
}

std::optional<std::string> huffman_decode(std::string_view code) {
    const HuffmanTree& tree = huffman_tree();
    std::string out;
    out.reserve(code.size() * 8 / 5); // The shortest codes are 5 bits.
    std::size_t node = 0;
    unsigned bits_since_symbol = 0;
    bool all_ones = true;
    for (const char c : code) {
        const auto byte = static_cast<unsigned char>(c);
        for (int bit = 7; bit >= 0; --bit) {
            const unsigned value = (unsigned{byte} >> static_cast<unsigned>(bit)) & 1U;
            ++bits_since_symbol;
            all_ones = all_ones && value == 1;
            const std::int16_t next = tree.node(node).child.at(value);
            if (next < 0) {
                return std::nullopt; // Can't happen with a complete code.
            }
            node = static_cast<std::size_t>(next);
            const std::int16_t symbol = tree.node(node).symbol;
            if (symbol >= 0) {
                if (symbol == eos) {
                    return std::nullopt;
                }
                out.push_back(static_cast<char>(symbol));
                node = 0;
                bits_since_symbol = 0;
                all_ones = true;
            }
        }
    }
    // What is left must be padding: under 8 bits, all ones (section 5.2).
    if (bits_since_symbol > 7 || !all_ones) {
        return std::nullopt;
    }
    return out;
}

// ---- DynamicTable ----------------------------------------------------------------

void DynamicTable::add(HeaderField field) {
    const std::size_t size = entry_size(field.name, field.value);
    if (size > max_size_) {
        evict_to(0); // Section 4.4: not an error; the table ends up empty.
        return;
    }
    evict_to(max_size_ - size);
    size_ += size;
    entries_.push_front(std::move(field));
}

void DynamicTable::resize(std::size_t max_size) {
    max_size_ = max_size;
    evict_to(max_size);
}

const HeaderField* DynamicTable::at(std::size_t index) const noexcept {
    return index < entries_.size() ? &entries_[index] : nullptr;
}

void DynamicTable::evict_to(std::size_t limit) {
    while (size_ > limit) {
        const HeaderField& oldest = entries_.back();
        size_ -= entry_size(oldest.name, oldest.value);
        entries_.pop_back();
    }
}

// ---- Decoder -----------------------------------------------------------------------

Decoder::Decoder(std::size_t max_table_size) noexcept
    : table_{max_table_size}
    , max_table_size_{max_table_size} {}

std::pair<std::string_view, std::string_view> Decoder::indexed(std::uint64_t index) const {
    if (index == 0) {
        throw Error("header index 0");
    }
    if (index <= static_table.size()) {
        const StaticEntry& entry = static_table.at(index - 1);
        return {entry.name, entry.value};
    }
    const HeaderField* entry = table_.at(index - static_table.size() - 1);
    if (entry == nullptr) {
        throw Error("header index beyond the tables");
    }
    return {entry->name, entry->value};
}

namespace {

/// Collects a block's fields while their list size is within the limit,
/// then only counts them (see Decoder::decode()).
class FieldList {
public:
    explicit FieldList(std::size_t max_size) noexcept
        : max_size_{max_size}
        , abandon_size_{max_size > std::numeric_limits<std::size_t>::max() / 4 ? max_size
                                                                               : 4 * max_size} {}

    /// Copies the field only while the list is within its limit.
    void keep(std::string_view name, std::string_view value) {
        size_ += entry_size(name, value);
        if (size_ > abandon_size_) {
            throw Error("header list far beyond the size limit");
        }
        if (size_ > max_size_) {
            result_.too_large = true;
            result_.fields.clear(); // No point holding on to a block that will be refused.
        }
        if (!result_.too_large) {
            result_.fields.push_back({.name = std::string{name}, .value = std::string{value}});
        }
    }

    [[nodiscard]] DecodedBlock take() { return std::move(result_); }

private:
    DecodedBlock result_;
    std::size_t size_ = 0;
    std::size_t max_size_;
    std::size_t abandon_size_;
};

} // namespace

DecodedBlock Decoder::decode(std::string_view block, std::size_t max_list_size) {
    FieldList list{max_list_size};
    Reader in{block};
    bool fields_started = false;
    while (!in.done()) {
        const std::uint8_t first = in.peek();
        if ((first & 0x80U) != 0) { // Indexed field (section 6.1).
            const auto [name, value] = indexed(in.integer(7));
            list.keep(name, value);
        } else if ((first & 0xE0U) == 0x20) { // Dynamic table size update (6.3).
            // Only at the start of a block, and no larger than advertised.
            if (fields_started) {
                throw Error("table size update after the first field");
            }
            const std::uint64_t size = in.integer(5);
            if (size > max_table_size_) {
                throw Error("table size update beyond the advertised limit");
            }
            table_.resize(static_cast<std::size_t>(size));
            continue;
        } else { // A literal (6.2): with incremental indexing, without, or never.
            const bool incremental = (first & 0xC0U) == 0x40;
            const std::uint64_t name_index = in.integer(incremental ? 6 : 4);
            // A name from the table is a view into it, copied only if kept
            // or added (adding may evict the entry it views).
            std::string literal_name;
            const std::string_view name =
                name_index == 0 ? (literal_name = in.string()) : indexed(name_index).first;
            const std::string value = in.string();
            list.keep(name, value);
            if (incremental) {
                table_.add({.name = std::string{name}, .value = value});
            }
        }
        fields_started = true;
    }
    return list.take();
}

// ---- Encoder -----------------------------------------------------------------------

Encoder::Encoder() noexcept
    : table_{default_table_size} {}

void Encoder::set_peer_max_table_size(std::size_t size) {
    const std::size_t ours = std::min(size, default_table_size);
    if (ours != table_.max_size()) {
        table_.resize(ours);
        pending_resize_ = ours;
    }
}

void Encoder::encode(std::span<const HeaderField> fields, std::string& out) {
    if (pending_resize_) {
        write_integer(out, 0x20, 5, *pending_resize_);
        pending_resize_.reset();
    }
    for (const HeaderField& field : fields) {
        encode_field(field, out);
    }
}

void Encoder::encode_field(const HeaderField& field, std::string& out) {
    // Look for the whole field, then for its name: in the static table,
    // then the dynamic one (whose indexes follow the static table's).
    std::size_t name_index = 0;
    for (std::size_t i = 0; i < static_table.size(); ++i) {
        if (static_table.at(i).name == field.name) {
            if (static_table.at(i).value == field.value) {
                write_integer(out, 0x80, 7, i + 1);
                return;
            }
            if (name_index == 0) {
                name_index = i + 1;
            }
        }
    }
    for (std::size_t i = 0; i < table_.count(); ++i) {
        const HeaderField& entry = *table_.at(i);
        if (entry.name == field.name) {
            if (entry.value == field.value) {
                write_integer(out, 0x80, 7, static_table.size() + i + 1);
                return;
            }
            if (name_index == 0) {
                name_index = static_table.size() + i + 1;
            }
        }
    }

    const Indexing indexing = indexing_for(field.name);
    switch (indexing) {
    case Indexing::Incremental:
        write_integer(out, 0x40, 6, name_index);
        break;
    case Indexing::Without:
        write_integer(out, 0x00, 4, name_index);
        break;
    case Indexing::Never:
        write_integer(out, 0x10, 4, name_index);
        break;
    }
    if (name_index == 0) {
        write_string(out, field.name);
    }
    write_string(out, field.value);
    if (indexing == Indexing::Incremental) {
        table_.add(field);
    }
}

} // namespace http::hpack
