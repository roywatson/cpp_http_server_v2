// Fuzzes HPACK (RFC 7541): the decoder, which reads what clients send, and
// the encoder and Huffman code, checked against the decoder.
//
// - Huffman-coding the input and decoding it gives the input back, and
//   huffman_encoded_size() predicts the coded size.
// - The input, as two header blocks on one connection, decodes or throws
//   hpack::Error, and keeps the dynamic table within its limit.
// - Whatever decodes, encoded again (on a connection with a different
//   table size), decodes to the same fields.

#include "check.hpp"
#include "http/hpack.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

using http::HeaderField;
using http::fuzz::check;
using http::hpack::Decoder;
using http::hpack::Encoder;

constexpr std::size_t max_list_size = std::size_t{64} * 1024;

void check_huffman(std::string_view input) {
    const std::string code = http::hpack::huffman_encode(input);
    check(code.size() == http::hpack::huffman_encoded_size(input), "the Huffman size is exact");
    check(http::hpack::huffman_decode(code) == input, "Huffman coding round-trips");
    static_cast<void>(http::hpack::huffman_decode(input)); // Arbitrary bytes: no crash.
}

void check_round_trip(const std::vector<HeaderField>& fields, std::size_t table_size) {
    // The encoder wants lowercase names, as HTTP/2 does.
    std::vector<HeaderField> lowered = fields;
    for (HeaderField& field : lowered) {
        std::ranges::transform(field.name, field.name.begin(), [](char c) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        });
    }
    Encoder encoder;
    encoder.set_peer_max_table_size(table_size);
    Decoder decoder{table_size};
    for (int i = 0; i < 2; ++i) { // The second time, from the dynamic table.
        std::string block;
        encoder.encode(lowered, block);
        const auto decoded = decoder.decode(block, max_list_size * 2);
        check(!decoded.too_large, "the encoded block isn't too large");
        check(decoded.fields.size() == lowered.size(), "every field round-trips");
        for (std::size_t j = 0; j < lowered.size() && j < decoded.fields.size(); ++j) {
            check(decoded.fields[j].name == lowered[j].name &&
                      decoded.fields[j].value == lowered[j].value,
                  "fields round-trip unchanged, in order");
        }
        check(decoder.table_size() <= table_size, "the table stays within its size");
    }
}

} // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer's interface
    const std::string_view input{reinterpret_cast<const char*>(data), size};
    check_huffman(input);

    // The first byte picks the table size; the rest is two blocks, split at
    // the middle.
    const std::size_t table_size =
        input.empty() ? 4096 : std::size_t{1} << (static_cast<unsigned char>(input[0]) & 0x0FU);
    const std::string_view blocks = input.empty() ? input : input.substr(1);
    Decoder decoder{table_size};
    std::vector<HeaderField> fields;
    try {
        for (const std::string_view block :
             {blocks.substr(0, blocks.size() / 2), blocks.substr(blocks.size() / 2)}) {
            auto decoded = decoder.decode(block, max_list_size);
            check(decoder.table_size() <= table_size, "the table stays within its size");
            if (!decoded.too_large) {
                fields.insert(fields.end(), decoded.fields.begin(), decoded.fields.end());
            }
        }
    } catch (const http::hpack::Error&) {
        return 0; // Malformed: the connection would end with COMPRESSION_ERROR.
    }
    check_round_trip(fields, 4096);
    check_round_trip(fields, 256);
    return 0;
}
