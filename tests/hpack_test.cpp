#include "http/hpack.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using http::HeaderField;
using http::hpack::Decoder;
using http::hpack::Encoder;
using http::hpack::huffman_decode;
using http::hpack::huffman_encode;

namespace {

/// Bytes from hex digits, e.g. "8286" -> "\x82\x86".
std::string from_hex(std::string_view hex) {
    std::string out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        out.push_back(static_cast<char>(std::stoi(std::string{hex.substr(i, 2)}, nullptr, 16)));
    }
    return out;
}

constexpr std::size_t no_limit = 1'000'000;

/// One example from RFC 7541, Appendix C: the header list, its encoding,
/// and the dynamic table's size after decoding it.
struct Example {
    std::string_view section;
    std::vector<HeaderField> fields;
    std::string_view hex;
    std::size_t table_size;
};

// Generated from RFC 7541, Appendix C.3 to C.6. Each section's three
// examples share one connection's dynamic table.
const std::vector<Example>& rfc_examples() {
    // clang-format off
    static const std::vector<Example> examples{
    {"C.3.1", {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}}, "828684410f7777772e6578616d706c652e636f6d", 57},
    {"C.3.2", {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}, {"cache-control", "no-cache"}}, "828684be58086e6f2d6361636865", 110},
    {"C.3.3", {{":method", "GET"}, {":scheme", "https"}, {":path", "/index.html"}, {":authority", "www.example.com"}, {"custom-key", "custom-value"}}, "828785bf400a637573746f6d2d6b65790c637573746f6d2d76616c7565", 164},
    {"C.4.1", {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}}, "828684418cf1e3c2e5f23a6ba0ab90f4ff", 57},
    {"C.4.2", {{":method", "GET"}, {":scheme", "http"}, {":path", "/"}, {":authority", "www.example.com"}, {"cache-control", "no-cache"}}, "828684be5886a8eb10649cbf", 110},
    {"C.4.3", {{":method", "GET"}, {":scheme", "https"}, {":path", "/index.html"}, {":authority", "www.example.com"}, {"custom-key", "custom-value"}}, "828785bf408825a849e95ba97d7f8925a849e95bb8e8b4bf", 164},
    {"C.5.1", {{":status", "302"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:21 GMT"}, {"location", "https://www.example.com"}}, "4803333032580770726976617465611d4d6f6e2c203231204f637420323031332032303a31333a323120474d546e1768747470733a2f2f7777772e6578616d706c652e636f6d", 222},
    {"C.5.2", {{":status", "307"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:21 GMT"}, {"location", "https://www.example.com"}}, "4803333037c1c0bf", 222},
    {"C.5.3", {{":status", "200"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:22 GMT"}, {"location", "https://www.example.com"}, {"content-encoding", "gzip"}, {"set-cookie", "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1"}}, "88c1611d4d6f6e2c203231204f637420323031332032303a31333a323220474d54c05a04677a69707738666f6f3d4153444a4b48514b425a584f5157454f50495541585157454f49553b206d61782d6167653d333630303b2076657273696f6e3d31", 215},
    {"C.6.1", {{":status", "302"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:21 GMT"}, {"location", "https://www.example.com"}}, "488264025885aec3771a4b6196d07abe941054d444a8200595040b8166e082a62d1bff6e919d29ad171863c78f0b97c8e9ae82ae43d3", 222},
    {"C.6.2", {{":status", "307"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:21 GMT"}, {"location", "https://www.example.com"}}, "4883640effc1c0bf", 222},
    {"C.6.3", {{":status", "200"}, {"cache-control", "private"}, {"date", "Mon, 21 Oct 2013 20:13:22 GMT"}, {"location", "https://www.example.com"}, {"content-encoding", "gzip"}, {"set-cookie", "foo=ASDJKHQKBZXOQWEOPIUAXQWEOIU; max-age=3600; version=1"}}, "88c16196d07abe941054d444a8200595040b8166e084a62d1bffc05a839bd9ab77ad94e7821dd7f2e6c7b335dfdfcd5b3960d5af27087f3672c1ab270fb5291f9587316065c003ed4ee5b1063d5007", 215},
    };
    // clang-format on
    return examples;
}

/// The examples of one section, e.g. "C.4".
std::vector<Example> section(std::string_view prefix) {
    std::vector<Example> out;
    for (const Example& example : rfc_examples()) {
        if (example.section.starts_with(prefix)) {
            out.push_back(example);
        }
    }
    return out;
}

} // namespace

// ---- Huffman -----------------------------------------------------------------

TEST_CASE("huffman_encode matches RFC 7541's examples", "[hpack]") {
    CHECK(huffman_encode("www.example.com") == from_hex("f1e3c2e5f23a6ba0ab90f4ff"));
    CHECK(huffman_encode("no-cache") == from_hex("a8eb10649cbf"));
    CHECK(huffman_encode("custom-key") == from_hex("25a849e95ba97d7f"));
    CHECK(huffman_encode("custom-value") == from_hex("25a849e95bb8e8b4bf"));
    CHECK(huffman_encode("").empty());
    CHECK(http::hpack::huffman_encoded_size("www.example.com") == 12);
}

TEST_CASE("Huffman coding round-trips every byte", "[hpack]") {
    std::string all;
    for (int c = 0; c < 256; ++c) {
        all.push_back(static_cast<char>(c));
    }
    for (const std::size_t length : {std::size_t{0}, std::size_t{1}, std::size_t{7}, all.size()}) {
        const std::string text = all.substr(all.size() - length);
        CAPTURE(length);
        CHECK(huffman_decode(huffman_encode(text)) == text);
    }
}

TEST_CASE("huffman_decode refuses malformed codes", "[hpack]") {
    // EOS (30 ones) as a symbol.
    CHECK_FALSE(huffman_decode(from_hex("ffffffff")).has_value());
    // A full byte of padding: more than 7 bits.
    CHECK_FALSE(huffman_decode(from_hex("f1e3c2e5f23a6ba0ab90f4ffff")).has_value());
    // Padding that isn't all ones: '0' is 00000, then 000 of padding.
    CHECK_FALSE(huffman_decode(from_hex("00")).has_value());
    // '0' then 111 of padding is fine.
    CHECK(huffman_decode(from_hex("07")) == "0");
}

// ---- Decoder -----------------------------------------------------------------------

TEST_CASE("Decoder decodes RFC 7541's example header blocks", "[hpack]") {
    // C.3 and C.4 are requests with a 4096-byte table; C.5 and C.6
    // responses with a 256-byte one, which evicts entries along the way.
    for (const auto& [prefix, table] :
         {std::pair{"C.3", std::size_t{4096}}, std::pair{"C.4", std::size_t{4096}},
          std::pair{"C.5", std::size_t{256}}, std::pair{"C.6", std::size_t{256}}}) {
        Decoder decoder{table};
        for (const Example& example : section(prefix)) {
            CAPTURE(example.section);
            const http::hpack::DecodedBlock block = decoder.decode(from_hex(example.hex), no_limit);
            CHECK(block.fields == example.fields);
            CHECK_FALSE(block.too_large);
            CHECK(decoder.table_size() == example.table_size);
        }
    }
}

TEST_CASE("Decoder refuses malformed header blocks", "[hpack]") {
    Decoder decoder;
    const auto refuses = [&](std::string_view hex) {
        CAPTURE(hex);
        CHECK_THROWS_AS(decoder.decode(from_hex(hex), no_limit), http::hpack::Error);
    };
    refuses("80");                                   // Index 0.
    refuses("be");                                   // Index 62: the dynamic table is empty.
    refuses("ff80808080808001");                     // An index beyond 2^32.
    refuses("ff8080808080808080808080808080808000"); // Zeros past 64 bits (from fuzzing).
    refuses("ff808080808000");                       // Even past 32 bits.
    refuses("41");                                   // A literal whose value is missing.
    refuses("4185");                                 // A string shorter than its length.
    refuses("40");                                   // A literal name missing.
    refuses("4184ffffffff");                         // A Huffman-coded value that is all EOS.
    refuses("823fe11f");                             // A size update after a field...
    refuses("3fe21f");                               // ...and one larger than advertised (4096).
}

TEST_CASE("Decoder applies table size updates", "[hpack]") {
    Decoder decoder;
    // :authority: www.example.com, indexed (57 bytes in the table).
    static_cast<void>(decoder.decode(from_hex("418cf1e3c2e5f23a6ba0ab90f4ff"), no_limit));
    CHECK(decoder.table_size() == 57);
    // A size update to 0 empties it, so index 62 no longer exists.
    static_cast<void>(decoder.decode(from_hex("20"), no_limit));
    CHECK(decoder.table_size() == 0);
    CHECK_THROWS_AS(decoder.decode(from_hex("be"), no_limit), http::hpack::Error);
}

TEST_CASE("Decoder stops keeping fields beyond the list size limit", "[hpack]") {
    Decoder decoder;
    // The first request of C.3: 4 fields, list size 3 + 3 + 5 + ... well
    // over 100 bytes with 32 bytes of overhead each.
    const std::string block = from_hex(section("C.3").front().hex);
    const http::hpack::DecodedBlock small = decoder.decode(block, 100);
    CHECK(small.too_large);
    CHECK(small.fields.empty());
    // The block was still decoded: its indexed field is in the table, so
    // the next block, which refers to it, decodes.
    CHECK(decoder.table_size() == 57);
    const http::hpack::DecodedBlock next =
        decoder.decode(from_hex(section("C.3")[1].hex), no_limit);
    CHECK(next.fields == section("C.3")[1].fields);
}

TEST_CASE("Decoder refuses a block whose fields add up far beyond the limit", "[hpack]") {
    // ":method: GET" from the static table, one byte for a 42-byte entry:
    // a few bytes can name far more than the limit.
    const auto gets = [](std::size_t count) {
        return std::string(count, '\x82');
    };
    Decoder decoder;
    // Over the limit, but within four times it: refused (431), not an error.
    const http::hpack::DecodedBlock over = decoder.decode(gets(50), 1000);
    CHECK(over.too_large);
    CHECK(over.fields.empty());
    // Beyond four times the limit: the connection ends.
    CHECK_THROWS_AS(decoder.decode(gets(100), 1000), http::hpack::Error);
}

TEST_CASE("Decoder keeps a field whose name's table entry it evicts", "[hpack]") {
    // A 100-byte table. The first block adds "x-long-name: v" (44 bytes);
    // the second adds a field that names it by index (62) and is too large
    // for both to fit, so adding it evicts the entry its name came from.
    Decoder decoder{100};
    const std::string first = std::string("\x40\x0bx-long-name\x01v");
    CHECK(decoder.decode(first, no_limit).fields ==
          std::vector<HeaderField>{{.name = "x-long-name", .value = "v"}});
    const std::string value(30, 'w');
    const std::string second = std::string("\x7e\x1e") + value;
    CHECK(decoder.decode(second, no_limit).fields ==
          std::vector<HeaderField>{{.name = "x-long-name", .value = value}});
    CHECK(decoder.table_size() == 32 + 11 + 30); // Only the new entry.
}

// ---- Encoder -----------------------------------------------------------------------

TEST_CASE("Encoder output decodes to the same fields", "[hpack]") {
    Encoder encoder;
    Decoder decoder;
    const std::vector<HeaderField> response{
        {":status", "200"},
        {"content-type", "text/html; charset=utf-8"},
        {"content-length", "1234"},
        {"date", "Mon, 07 Dec 2026 08:00:00 GMT"},
        {"cache-control", "no-cache"},
        {"set-cookie", "session=secret"},
        {"x-custom", ""},
    };
    std::string first;
    encoder.encode(response, first);
    CHECK(decoder.decode(first, no_limit).fields == response);

    std::string second;
    encoder.encode(response, second);
    CHECK(second.size() < first.size());
    CHECK(decoder.decode(second, no_limit).fields == response);
}

TEST_CASE("Encoder indexes recurring fields but not changing ones", "[hpack]") {
    Encoder encoder;
    Decoder decoder;
    const std::vector<HeaderField> recurring{
        {"content-type", "text/html; charset=utf-8"},
        {"cache-control", "no-cache"},
        {"x-custom", "value"},
    };
    std::string out;
    encoder.encode(recurring, out);
    static_cast<void>(decoder.decode(out, no_limit));
    // The second time, each is an index into the dynamic table: a byte each.
    out.clear();
    encoder.encode(recurring, out);
    CHECK(out.size() == recurring.size());
    CHECK(decoder.decode(out, no_limit).fields == recurring);

    // A date is sent in full every time, and leaves the table alone.
    const std::vector<HeaderField> date{{"date", "Mon, 07 Dec 2026 08:00:00 GMT"}};
    std::string first;
    encoder.encode(date, first);
    std::string again;
    encoder.encode(date, again);
    CHECK(again == first);
    CHECK(again.size() > 10);
}

TEST_CASE("Encoder sends credentials as never-indexed literals", "[hpack]") {
    Encoder encoder;
    std::string out;
    const std::vector<HeaderField> fields{{"set-cookie", "a=b"}};
    encoder.encode(fields, out);
    // 0001xxxx: never indexed, with set-cookie's static name index (55),
    // which takes the 4-bit prefix's maximum (15) plus 40.
    CHECK(out.substr(0, 2) == from_hex("1f28"));
    // And it isn't added to the table: the second encoding is the same.
    std::string again;
    encoder.encode(fields, again);
    CHECK(again == out);
}

TEST_CASE("Encoder follows the peer's table size", "[hpack]") {
    Encoder encoder;
    Decoder decoder;
    const std::vector<HeaderField> fields{{"x-repeated", "the same value"}};
    std::string out;
    encoder.encode(fields, out);
    CHECK(decoder.decode(out, no_limit).fields == fields);
    CHECK(decoder.table_size() > 0);

    // The peer allows no table: the next block starts with a size update
    // to 0, and nothing is indexed after it.
    encoder.set_peer_max_table_size(0);
    out.clear();
    encoder.encode(fields, out);
    CHECK(static_cast<unsigned char>(out.front()) == 0x20);
    CHECK(decoder.decode(out, no_limit).fields == fields);
    CHECK(decoder.table_size() == 0);
}
