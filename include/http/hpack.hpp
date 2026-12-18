#pragma once

// HPACK (RFC 7541): the header compression of HTTP/2.

#include "http/config.hpp"

#if !HTTP_ENABLE_HTTP2
#error "http/hpack.hpp needs HTTP/2 built in: configure with -DHTTP_ENABLE_HTTP2=ON"
#endif

#include "http/headers.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace http::hpack {

/// A header block that can't be decoded. In HTTP/2 that is a connection
/// error (COMPRESSION_ERROR): the decoder's state may no longer match the
/// encoder's, so no later block on the connection could be trusted.
class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// The dynamic table size both ends start with (SETTINGS_HEADER_TABLE_SIZE).
inline constexpr std::size_t default_table_size = 4096;

/// Encodes `text` with HPACK's Huffman code (RFC 7541, Appendix B).
[[nodiscard]] std::string huffman_encode(std::string_view text);

/// The length of huffman_encode(text), without encoding it.
[[nodiscard]] std::size_t huffman_encoded_size(std::string_view text);

/// Decodes a Huffman-coded string. Nothing if it is malformed: it contains
/// the EOS symbol, or ends with padding that is longer than 7 bits or not
/// all ones.
[[nodiscard]] std::optional<std::string> huffman_decode(std::string_view code);

/// The size of an entry in the dynamic table: its name and value plus 32
/// bytes of overhead (RFC 7541, section 4.1). The same measure counts
/// against SETTINGS_MAX_HEADER_LIST_SIZE.
[[nodiscard]] constexpr std::size_t entry_size(std::string_view name,
                                               std::string_view value) noexcept {
    return name.size() + value.size() + 32;
}

/// The table of recently sent fields that each side keeps in step: newest
/// first, oldest evicted when the size limit is reached. Not for direct
/// use; public so the encoder and decoder can share it.
class DynamicTable {
public:
    explicit DynamicTable(std::size_t max_size) noexcept
        : max_size_{max_size} {}

    /// Adds a field, evicting the oldest entries to make room. A field
    /// larger than the whole table empties it and isn't added.
    void add(HeaderField field);

    /// Changes the size limit, evicting entries that no longer fit.
    void resize(std::size_t max_size);

    /// The entry at `index`, 0 being the newest. Null if out of range.
    [[nodiscard]] const HeaderField* at(std::size_t index) const noexcept;

    [[nodiscard]] std::size_t count() const noexcept { return entries_.size(); }

    [[nodiscard]] std::size_t size() const noexcept { return size_; }

    [[nodiscard]] std::size_t max_size() const noexcept { return max_size_; }

private:
    void evict_to(std::size_t limit);

    std::deque<HeaderField> entries_; ///< Newest at the front.
    std::size_t size_ = 0;
    std::size_t max_size_;
};

/// What decoding a header block produced.
struct DecodedBlock {
    std::vector<HeaderField> fields;
    /// The fields exceeded the list size limit given to decode(): `fields`
    /// is incomplete, and the request should be refused (431). The block
    /// was still decoded to its end, so the dynamic table stays in step.
    bool too_large = false;
};

/// Decodes the header blocks one peer sends. The dynamic table carries over
/// from block to block, so one Decoder serves a whole connection, and every
/// block on it must be decoded, in order.
class Decoder {
public:
    /// `max_table_size` is the SETTINGS_HEADER_TABLE_SIZE this endpoint
    /// advertised: the peer's encoder may use a table up to that size.
    explicit Decoder(std::size_t max_table_size = default_table_size) noexcept;

    /// Decodes one complete header block (a HEADERS frame's fragment and
    /// any CONTINUATIONs, joined). Stops keeping fields once their entry
    /// sizes add up to more than `max_list_size`, but decodes to the end,
    /// counting sizes without copying fields. Throws hpack::Error if the
    /// block is malformed, or if its fields add up to more than four times
    /// `max_list_size`: a few bytes can name a large table entry many
    /// times over, and no client needs to send that much beyond the limit.
    [[nodiscard]] DecodedBlock decode(std::string_view block, std::size_t max_list_size);

    /// The dynamic table's current size, by entry_size().
    [[nodiscard]] std::size_t table_size() const noexcept { return table_.size(); }

private:
    /// The field at `index` in the static or dynamic table, as views into
    /// it: valid until the dynamic table changes.
    [[nodiscard]] std::pair<std::string_view, std::string_view> indexed(std::uint64_t index) const;

    DynamicTable table_;
    std::size_t max_table_size_;
};

/// Encodes the header blocks one endpoint sends, keeping the peer's
/// decoder's dynamic table in step.
///
/// Fields that recur with the same value (content-type, cache-control,
/// server) are added to the dynamic table, so later blocks send them as a
/// one-byte index. Values that change on every response (date,
/// content-length, etag) are sent without indexing, so they don't push the
/// useful entries out, and credentials (set-cookie, authorization) as
/// never-indexed, which tells intermediaries not to compress them either.
class Encoder {
public:
    Encoder() noexcept;

    /// The peer's SETTINGS_HEADER_TABLE_SIZE. The encoder's table is the
    /// smaller of this and default_table_size; a change is announced at
    /// the start of the next block.
    void set_peer_max_table_size(std::size_t size);

    /// Appends `fields`, as one header block, to `out`. Names must already
    /// be lowercase, as HTTP/2 requires.
    void encode(std::span<const HeaderField> fields, std::string& out);

private:
    void encode_field(const HeaderField& field, std::string& out);

    DynamicTable table_;
    /// A size to announce at the start of the next block.
    std::optional<std::size_t> pending_resize_;
};

} // namespace http::hpack
