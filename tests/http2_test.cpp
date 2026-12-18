#include "http/http2.hpp"
#include "support/http2.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using http::HeaderField;
using http::Request;
using http::Response;
using http::Router;
using http::ServerConfig;
using http::Status;
using http::http2::ErrorCode;
using http::http2::FrameType;
using http::http2::Session;

using namespace std::chrono_literals;

namespace {

using http::test::h2::ack;
using http::test::h2::end_headers;
using http::test::h2::end_stream;
using http::test::h2::Frame;
using http::test::h2::frame;
using http::test::h2::get32;
using http::test::h2::padded;
using http::test::h2::priority;
using http::test::h2::request_fields;
using http::test::h2::settings;
using http::test::h2::StreamResponse;
using http::test::h2::take_frames;
using http::test::h2::Tracker;
using http::test::h2::u32;

using ClientResponse = StreamResponse;

/// Plays the client's side against a Session, with no sockets.
class Client {
public:
    explicit Client(const Router& router, ServerConfig config = {})
        : config_{std::move(config)}
        , session_{config_, router} {}

    /// The preface and `client_settings`, then what the server sent.
    std::vector<Frame> connect(const std::string& client_settings = settings()) {
        send(std::string{http::http2::client_preface} + client_settings);
        return read();
    }

    void send(std::string_view bytes) { session_.receive(bytes); }

    /// Everything the server has to send now.
    std::vector<Frame> read() {
        std::string bytes;
        while (session_.wants_to_write()) {
            bytes += session_.take_output();
        }
        std::vector<Frame> frames = take_frames(bytes);
        REQUIRE(bytes.empty()); // Only whole frames.
        for (const Frame& f : frames) {
            tracker_.track(f);
        }
        return frames;
    }

    /// A header block for `fields`, from this client's encoder.
    std::string block(const std::vector<HeaderField>& fields) {
        std::string out;
        encoder_.encode(fields, out);
        return out;
    }

    static std::vector<HeaderField> request(std::string method, std::string path,
                                            std::vector<HeaderField> extra = {}) {
        return request_fields(std::move(method), std::move(path), std::move(extra));
    }

    /// Sends a request on `stream`, with `body` in one DATA frame if any.
    void send_request(std::uint32_t stream, const std::vector<HeaderField>& fields,
                      std::optional<std::string> body = std::nullopt) {
        send(frame(FrameType::Headers, end_headers | (body ? 0U : end_stream), stream,
                   block(fields)));
        if (body) {
            send(frame(FrameType::Data, end_stream, stream, *body));
        }
    }

    ClientResponse& response(std::uint32_t stream) { return tracker_.response(stream); }

    Session& session() { return session_; }

    [[nodiscard]] const std::vector<Frame>& goaways() const { return tracker_.goaways(); }

    [[nodiscard]] std::optional<ErrorCode> goaway_code() const { return tracker_.goaway_code(); }

private:
    ServerConfig config_;
    Session session_;
    http::hpack::Encoder encoder_;
    Tracker tracker_;
};

Router test_router() {
    Router router;
    router.get("/hello", [](const Request&) { return Response::text(Status::Ok, "hello"); });
    router.get("/big/{size}", [](const Request& request) {
        const auto size = std::stoul(request.path.substr(5));
        return Response::text(Status::Ok, std::string(size, 'x'));
    });
    router.get("/describe", [](const Request& request) {
        std::string out = std::string{to_string(request.version)} + " " + request.path + "?" +
                          request.query + "\n";
        for (const HeaderField& field : request.headers) {
            out += field.name + ": " + field.value + "\n";
        }
        return Response::text(Status::Ok, out);
    });
    router.post("/echo", [](const Request& request) {
        std::string out = request.body;
        for (const HeaderField& field : request.trailers) {
            out += "\n" + field.name + ": " + field.value;
        }
        return Response::text(Status::Ok, out);
    });
    router.post("/length", [](const Request& request) {
        return Response::text(Status::Ok, std::to_string(request.body.size()));
    });
    router.get("/stream", [](const Request&) {
        const auto pieces = std::make_shared<int>(0);
        return Response::streaming(Status::Ok, "text/plain",
                                   [pieces]() -> std::optional<std::string> {
                                       if (*pieces == 3) {
                                           return std::nullopt;
                                       }
                                       return "piece " + std::to_string((*pieces)++) + "\n";
                                   });
    });
    router.get("/broken-stream", [](const Request&) {
        return Response::streaming(Status::Ok, "text/plain", []() -> std::optional<std::string> {
            throw std::runtime_error("disk on fire");
        });
    });
    router.get("/bad-header", [](const Request&) {
        Response response = Response::text(Status::Ok, "x");
        response.headers.set("X-Bad", "line\nbreak");
        return response;
    });
    return router;
}

} // namespace

// ---- The connection ------------------------------------------------------------

TEST_CASE("Session starts with its SETTINGS and acknowledges the client's", "[http2]") {
    const Router router = test_router();
    Client client{router};
    const std::vector<Frame> frames = client.connect();
    REQUIRE(frames.size() == 3);
    CHECK(frames[0].type == FrameType::Settings);
    CHECK(frames[0].flags == 0);
    // SETTINGS_MAX_CONCURRENT_STREAMS = 100 is among them.
    CHECK(frames[0].payload.find(std::string{"\x00\x03\x00\x00\x00\x64", 6}) != std::string::npos);
    CHECK(frames[1].type == FrameType::WindowUpdate);
    CHECK(frames[1].stream == 0);
    CHECK(frames[2].type == FrameType::Settings);
    CHECK(frames[2].flags == ack);
}

TEST_CASE("Session answers PING and ignores unknown frames", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(frame(static_cast<FrameType>(0xEE), 0, 0, "whatever"));
    client.send(frame(FrameType::Ping, 0, 0, "12345678"));
    const std::vector<Frame> frames = client.read();
    REQUIRE(frames.size() == 1);
    CHECK(frames[0].type == FrameType::Ping);
    CHECK(frames[0].flags == ack);
    CHECK(frames[0].payload == "12345678");
}

TEST_CASE("Session accepts its input in any pieces", "[http2]") {
    const Router router = test_router();
    Client client{router};
    std::string all = std::string{http::http2::client_preface} + settings();
    all += frame(FrameType::Headers, end_headers | end_stream, 1,
                 client.block(Client::request("GET", "/hello")));
    for (const char c : all) {
        client.send(std::string_view{&c, 1});
    }
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "200");
    CHECK(client.response(1).body == "hello");
}

// ---- Requests and responses ---------------------------------------------------

TEST_CASE("Session serves a GET", "[http2]") {
    const Router router = test_router();
    std::vector<std::string> log;
    ServerConfig config;
    config.on_access = [&](const http::AccessLogEntry& entry) {
        log.push_back(std::string{entry.method} + " " + std::string{entry.target} + " " +
                      std::to_string(code(entry.status)));
    };
    Client client{router, config};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/hello"));
    static_cast<void>(client.read());

    const ClientResponse& response = client.response(1);
    CHECK(response.status() == "200");
    CHECK(response.get("content-type") == "text/plain; charset=utf-8");
    CHECK(response.get("content-length") == "5");
    CHECK(response.get("date").has_value());
    CHECK(response.body == "hello");
    CHECK(response.ended);
    CHECK(log == std::vector<std::string>{"GET /hello 200"});
    CHECK(client.session().open_streams() == 0);
}

TEST_CASE("Session gives handlers an HTTP/1.1-shaped request", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1,
                        Client::request("GET", "/describe?q=1",
                                        {{"cookie", "a=1"}, {"accept", "*/*"}, {"cookie", "b=2"}}));
    static_cast<void>(client.read());
    // The version, the decoded path, the query, a Host from :authority,
    // and the cookie crumbs joined into one field.
    CHECK(client.response(1).body == "HTTP/2 /describe?q=1\n"
                                     "accept: */*\n"
                                     "cookie: a=1; b=2\n"
                                     "host: example.com\n");
}

TEST_CASE("Session answers HEAD with the headers GET would get", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("HEAD", "/hello"));
    const std::vector<Frame> frames = client.read();
    CHECK(client.response(1).get("content-length") == "5");
    CHECK(client.response(1).body.empty());
    CHECK(client.response(1).ended);
    CHECK(std::ranges::none_of(frames, [](const Frame& f) { return f.type == FrameType::Data; }));
}

TEST_CASE("Session reads a body in DATA frames, padding and trailers included", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(
        frame(FrameType::Headers, end_headers, 1, client.block(Client::request("POST", "/echo"))));
    client.send(frame(FrameType::Data, 0, 1, "hello, "));
    std::string padded_data;
    padded_data.push_back(3);
    padded_data += "world";
    padded_data += std::string(3, '\0');
    client.send(frame(FrameType::Data, padded, 1, padded_data));
    client.send(frame(FrameType::Headers, end_headers | end_stream, 1,
                      client.block({{"checksum", "abc"}})));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "hello, world\nchecksum: abc");
}

TEST_CASE("Session takes a header block in HEADERS and CONTINUATION frames", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    const std::string block = client.block(Client::request("GET", "/hello"));
    client.send(frame(FrameType::Headers, end_stream, 1, block.substr(0, 3)));
    client.send(frame(FrameType::Continuation, 0, 1, block.substr(3, 4)));
    client.send(frame(FrameType::Continuation, end_headers, 1, block.substr(7)));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "hello");
}

TEST_CASE("Session splits a large header block into CONTINUATION frames", "[http2]") {
    Router router;
    router.get("/", [](const Request&) {
        Response response = Response::text(Status::Ok, "ok");
        response.headers.set("X-Large", std::string(40'000, 'a'));
        return response;
    });
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/"));
    const std::vector<Frame> frames = client.read();
    CHECK(std::ranges::count(frames, FrameType::Continuation, &Frame::type) >= 1);
    CHECK(client.response(1).get("x-large") == std::string(40'000, 'a'));
}

TEST_CASE("Session streams a body produced piece by piece", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/stream"));
    static_cast<void>(client.read());
    CHECK_FALSE(client.response(1).get("content-length").has_value());
    CHECK(client.response(1).body == "piece 0\npiece 1\npiece 2\n");
    CHECK(client.response(1).ended);
}

TEST_CASE("Session resets a stream whose body fails, and answers 500 for a bad header", "[http2]") {
    const Router router = test_router();
    std::vector<std::string> errors;
    ServerConfig config;
    config.on_error = [&](std::string_view message) {
        errors.emplace_back(message);
    };
    Client client{router, config};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/broken-stream"));
    client.send_request(3, Client::request("GET", "/bad-header"));
    static_cast<void>(client.read());
    CHECK(client.response(1).reset == ErrorCode::InternalError);
    CHECK(client.response(3).status() == "500");
    REQUIRE(errors.size() == 2);
    CHECK(std::ranges::any_of(
        errors, [](const std::string& e) { return e.find("disk on fire") != std::string::npos; }));
    // The connection carries on.
    client.send_request(5, Client::request("GET", "/hello"));
    static_cast<void>(client.read());
    CHECK(client.response(5).body == "hello");
}

TEST_CASE("Session answers unacceptable requests with HTTP status codes", "[http2]") {
    const Router router = test_router();
    ServerConfig config;
    config.parser_limits.max_body_bytes = 10;
    Client client{router, config};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("BREW", "/hello"));
    client.send_request(3, Client::request("GET", "/a%zz"));
    client.send_request(5, Client::request("POST", "/echo"), std::string(20, 'x'));
    client.send_request(7, Client::request("GET", "/nowhere"));
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "501");
    CHECK(client.response(3).status() == "400");
    CHECK(client.response(5).status() == "413");
    CHECK(client.response(7).status() == "404");
}

TEST_CASE("Session holds requests to HTTP/1.1's header count and request line limits", "[http2]") {
    const Router router = test_router();
    ServerConfig config;
    config.parser_limits.max_header_count = 5;
    config.parser_limits.max_request_line = 100;
    Client client{router, config};
    static_cast<void>(client.connect());
    const auto fields = [](int count, const std::string& name) {
        std::vector<HeaderField> extra;
        extra.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            extra.push_back({.name = name, .value = "v" + std::to_string(i)});
        }
        return extra;
    };
    // :authority adds Host, so 4 more make 5.
    client.send_request(1, Client::request("GET", "/hello", fields(4, "x-ok")));
    client.send_request(3, Client::request("GET", "/hello", fields(5, "x-many")));
    // Cookie is split into fields over HTTP/2 only for compression: it counts once.
    client.send_request(5, Client::request("GET", "/hello", fields(10, "cookie")));
    client.send_request(7, Client::request("GET", "/" + std::string(100, 'p')));
    client.send_request(9, Client::request("GET", "/" + std::string(99, 'p')));
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "200");
    CHECK(client.response(3).status() == "431");
    CHECK(client.response(5).status() == "200");
    CHECK(client.response(7).status() == "414");
    CHECK(client.response(9).status() == "404");

    // Trailers count too, as over HTTP/1.1: Host and 5 trailers make 6.
    client.send(
        frame(FrameType::Headers, end_headers, 11, client.block(Client::request("POST", "/echo"))));
    client.send(frame(FrameType::Data, 0, 11, "body"));
    client.send(frame(FrameType::Headers, end_headers | end_stream, 11,
                      client.block(fields(5, "x-trailer"))));
    static_cast<void>(client.read());
    CHECK(client.response(11).status() == "431");
    CHECK(client.goaways().empty());
}

TEST_CASE("Session sends 100 Continue to a client waiting to send its body", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(frame(FrameType::Headers, end_headers, 1,
                      client.block(Client::request(
                          "POST", "/echo", {{.name = "expect", .value = "100-continue"}}))));
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "100");
    CHECK_FALSE(client.response(1).ended);

    client.send(frame(FrameType::Data, end_stream, 1, "ping"));
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "200");
    CHECK(client.response(1).body == "ping");

    // Not for a request without a body to come.
    client.send_request(
        3, Client::request("GET", "/hello", {{.name = "expect", .value = "100-continue"}}));
    client.send(frame(FrameType::Headers, end_headers, 5,
                      client.block(Client::request("POST", "/echo",
                                                   {{.name = "expect", .value = "100-continue"},
                                                    {.name = "content-length", .value = "0"}}))));
    const std::vector<Frame> frames = client.read();
    CHECK(std::ranges::none_of(
        frames, [](const Frame& f) { return f.type == FrameType::Headers && f.stream == 5; }));
    CHECK(client.response(3).status() == "200");
}

// ---- Multiplexing and flow control -------------------------------------------------

TEST_CASE("Session interleaves responses and respects the client's windows", "[http2]") {
    const Router router = test_router();
    Client client{router};
    // A stream window of 1000 bytes; the connection's stays at 65535.
    static_cast<void>(client.connect(settings({{0x4, 1000}})));
    client.send_request(1, Client::request("GET", "/big/5000"));
    client.send_request(3, Client::request("GET", "/big/5000"));
    const std::vector<Frame> frames = client.read();

    // Each stream got exactly its window's worth, in frames that alternate.
    CHECK(client.response(1).body.size() == 1000);
    CHECK(client.response(3).body.size() == 1000);
    std::vector<std::uint32_t> data_streams;
    for (const Frame& f : frames) {
        if (f.type == FrameType::Data) {
            data_streams.push_back(f.stream);
        }
    }
    REQUIRE(data_streams.size() >= 2);
    CHECK(data_streams[0] != data_streams[1]);
    CHECK_FALSE(client.session().wants_to_write());

    // Opening stream 3's window lets only stream 3 continue.
    client.send(frame(FrameType::WindowUpdate, 0, 3, u32(4000)));
    static_cast<void>(client.read());
    CHECK(client.response(1).body.size() == 1000);
    CHECK(client.response(3).body.size() == 5000);
    CHECK(client.response(3).ended);

    // A larger initial window applies to the open stream too.
    client.send(settings({{0x4, 100'000}}));
    static_cast<void>(client.read());
    CHECK(client.response(1).body.size() == 5000);
    CHECK(client.response(1).ended);
}

TEST_CASE("Session stops at the connection window", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/big/100000"));
    static_cast<void>(client.read());
    CHECK(client.response(1).body.size() == 65535);
    client.send(frame(FrameType::WindowUpdate, 0, 0, u32(100'000)));
    client.send(frame(FrameType::WindowUpdate, 0, 1, u32(100'000)));
    static_cast<void>(client.read());
    CHECK(client.response(1).body.size() == 100'000);
}

TEST_CASE("Session opens its receive windows as it reads", "[http2]") {
    const Router router = test_router();
    ServerConfig config;
    config.parser_limits.max_body_bytes = std::size_t{4} << 20U;
    Client client{router, config};
    static_cast<void>(client.connect());
    client.send(frame(FrameType::Headers, end_headers, 1,
                      client.block(Client::request("POST", "/length"))));
    // Well beyond the 64 KiB default: 2 MiB in 16 KiB frames, which only
    // fits if the server keeps both windows open.
    const std::string piece(16384, 'y');
    for (int i = 0; i < 128; ++i) {
        client.send(frame(FrameType::Data, i == 127 ? end_stream : 0, 1, piece));
    }
    static_cast<void>(client.read());
    CHECK(client.goaways().empty());
    CHECK(client.response(1).body == std::to_string(2U << 20U));
}

namespace {

/// Uploads a body of `size` bytes on each of `streams` (already opened with
/// HEADERS), a frame per stream in turn, as far as the server's windows
/// allow at each step, as a well-behaved client would. Returns how much
/// each stream sent before every window closed or every body was done.
std::map<std::uint32_t, std::size_t>
upload(Client& client, const std::vector<std::uint32_t>& streams, std::size_t size) {
    // The connection's window as connect() left it: opened to the full
    // receive window.
    std::int64_t connection = http::http2::receive_window;
    std::map<std::uint32_t, std::int64_t> window;
    std::map<std::uint32_t, std::size_t> sent;
    for (const std::uint32_t id : streams) {
        window[id] = 65535;
        sent[id] = 0;
    }
    const auto absorb = [&] {
        for (const Frame& f : client.read()) {
            if (f.type == FrameType::WindowUpdate) {
                (f.stream == 0 ? connection : window[f.stream]) += get32(f.payload);
            }
        }
    };
    absorb();
    for (bool progress = true; progress;) {
        progress = false;
        for (const std::uint32_t id : streams) {
            const std::int64_t allowed = std::min(connection, window[id]);
            const std::size_t n =
                std::min({std::size_t{16384}, size - sent[id],
                          static_cast<std::size_t>(std::max<std::int64_t>(allowed, 0))});
            if (n == 0) {
                continue;
            }
            const bool last = sent[id] + n == size;
            client.send(frame(FrameType::Data, last ? end_stream : 0U, id, std::string(n, 'u')));
            sent[id] += n;
            connection -= static_cast<std::int64_t>(n);
            window[id] -= static_cast<std::int64_t>(n);
            progress = true;
            absorb();
        }
    }
    return sent;
}

void open_uploads(Client& client, const std::vector<std::uint32_t>& streams) {
    for (const std::uint32_t id : streams) {
        client.send(frame(FrameType::Headers, end_headers, id,
                          client.block(Client::request("POST", "/length"))));
    }
}

} // namespace

TEST_CASE("Session lets one upload at a time use a large window", "[http2]") {
    // Bodies are buffered whole, so only the oldest stream receiving one
    // gets more than the default window: concurrent uploads can't fill the
    // connection window between them and stall (as three 900 KiB uploads
    // did in 1.6.0), and memory stays bounded.
    const Router router = test_router();
    const auto stream_increments = [](const std::vector<Frame>& frames, std::uint32_t id) {
        std::uint64_t total = 0;
        for (const Frame& f : frames) {
            if (f.type == FrameType::WindowUpdate && f.stream == id) {
                total += get32(f.payload);
            }
        }
        return total;
    };

    SECTION("only the oldest stream's window opens") {
        Client client{router};
        static_cast<void>(client.connect());
        open_uploads(client, {1, 3, 5});
        const std::vector<Frame> frames = client.read();
        CHECK(stream_increments(frames, 1) == http::http2::receive_window - 65535U);
        CHECK(stream_increments(frames, 3) == 0);
        CHECK(stream_increments(frames, 5) == 0);
        // A stream waiting its turn that sends beyond 64 KiB is reset.
        for (int i = 0; i < 4; ++i) {
            client.send(frame(FrameType::Data, 0, 3, std::string(16384, 'x')));
        }
        static_cast<void>(client.read());
        CHECK(client.response(3).reset == ErrorCode::FlowControlError);
        CHECK(client.goaways().empty());
    }
    SECTION("concurrent uploads all finish, one after another") {
        Client client{router};
        static_cast<void>(client.connect());
        open_uploads(client, {1, 3, 5});
        constexpr std::size_t size = std::size_t{900} * 1024;
        const auto sent = upload(client, {1, 3, 5}, size);
        for (const std::uint32_t id : {1U, 3U, 5U}) {
            CHECK(sent.at(id) == size);
            CHECK(client.response(id).body == std::to_string(size));
        }
    }
    SECTION("the next upload's turn comes when one is reset") {
        Client client{router};
        static_cast<void>(client.connect());
        open_uploads(client, {1, 3});
        static_cast<void>(client.read());
        client.send(frame(FrameType::RstStream, 0, 1, u32(0x8)));
        CHECK(stream_increments(client.read(), 3) == http::http2::receive_window - 65535U);
    }
    SECTION("an upload may be as large as max_body_bytes, however large") {
        ServerConfig config;
        config.parser_limits.max_body_bytes = std::numeric_limits<std::size_t>::max();
        Client client{router, config};
        static_cast<void>(client.connect());
        open_uploads(client, {1});
        CHECK(upload(client, {1}, std::size_t{3} << 20U).at(1) == std::size_t{3} << 20U);
        CHECK(client.response(1).body == std::to_string(std::size_t{3} << 20U));
    }
}

TEST_CASE("Session times an upload waiting its turn only once it can send", "[http2]") {
    // A browser uploading two files at once: the second waits for the
    // first, its window used up, and must not get 408 for the wait.
    const Router router = test_router();
    ServerConfig config;
    config.timeouts.request = 1s;
    Client client{router, config};
    static_cast<void>(client.connect());
    const auto opened = std::chrono::steady_clock::now();
    open_uploads(client, {1, 3});
    static_cast<void>(client.read());
    // Stream 3 uses up its default window, and waits.
    for (int i = 0; i < 3; ++i) {
        client.send(frame(FrameType::Data, 0, 3, std::string(16384, 'x')));
    }
    client.send(frame(FrameType::Data, 0, 3, std::string(16383, 'x')));
    std::this_thread::sleep_for(100ms);
    // Stream 1 finishes; stream 3's turn starts now.
    client.send(frame(FrameType::Data, end_stream, 1, "done"));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "4");

    // Timed from its HEADERS, stream 3 would have run out of time here.
    client.session().expire(opened + 1s + 50ms);
    static_cast<void>(client.read());
    CHECK(client.response(3).fields.empty());
    const auto deadline = client.session().next_deadline();
    REQUIRE(deadline.has_value());
    CHECK(deadline.value_or(opened) >= opened + 1s + 100ms);
}

// ---- Protocol errors ----------------------------------------------------------------

TEST_CASE("Session ends the connection on connection errors", "[http2]") {
    const Router router = test_router();
    const auto fails_with = [&](const std::string& after_settings, ErrorCode expected) {
        Client client{router};
        static_cast<void>(client.connect());
        client.send(after_settings);
        static_cast<void>(client.read());
        CHECK(client.goaway_code() == expected);
        CHECK(client.session().finished());
    };
    SECTION("DATA on stream 0") {
        fails_with(frame(FrameType::Data, 0, 0, "x"), ErrorCode::ProtocolError);
    }
    SECTION("a stream with an even ID") {
        Client client{router};
        fails_with(frame(FrameType::Headers, end_headers | end_stream, 2,
                         client.block(Client::request("GET", "/hello"))),
                   ErrorCode::ProtocolError);
    }
    SECTION("a frame larger than the maximum") {
        fails_with(frame(FrameType::Data, 0, 1, std::string(16385, 'x')),
                   ErrorCode::FrameSizeError);
    }
    SECTION("a PING of the wrong size") {
        fails_with(frame(FrameType::Ping, 0, 0, "1234"), ErrorCode::FrameSizeError);
    }
    SECTION("SETTINGS with an invalid frame size") {
        fails_with(settings({{0x5, 100}}), ErrorCode::ProtocolError);
    }
    SECTION("a window beyond 2^31-1") {
        fails_with(frame(FrameType::WindowUpdate, 0, 0, u32(0x7FFF'FFFF)),
                   ErrorCode::FlowControlError);
    }
    SECTION("a header block HPACK can't decode") {
        fails_with(frame(FrameType::Headers, end_headers | end_stream, 1, "\x80"),
                   ErrorCode::CompressionError);
    }
    SECTION("something other than CONTINUATION in a header block") {
        fails_with(frame(FrameType::Headers, 0, 1, "") + frame(FrameType::Ping, 0, 0, "12345678"),
                   ErrorCode::ProtocolError);
    }
    SECTION("PUSH_PROMISE from a client") {
        fails_with(frame(FrameType::PushPromise, end_headers, 1, u32(2)), ErrorCode::ProtocolError);
    }
}

TEST_CASE("Session refuses a bad preface or a first frame that isn't SETTINGS", "[http2]") {
    const Router router = test_router();
    {
        Client client{router};
        client.send("GET / HTTP/1.1\r\nHost: x\r\n\r\n");
        static_cast<void>(client.read());
        CHECK(client.goaway_code() == ErrorCode::ProtocolError);
    }
    {
        Client client{router};
        client.send(std::string{http::http2::client_preface} +
                    frame(FrameType::Ping, 0, 0, "12345678"));
        static_cast<void>(client.read());
        CHECK(client.goaway_code() == ErrorCode::ProtocolError);
    }
}

TEST_CASE("Session resets malformed requests", "[http2]") {
    const Router router = test_router();
    const auto reset_with = [&](const std::vector<HeaderField>& fields) {
        Client client{router};
        static_cast<void>(client.connect());
        client.send_request(1, fields);
        static_cast<void>(client.read());
        CHECK(client.response(1).reset == ErrorCode::ProtocolError);
        CHECK(client.goaways().empty()); // Only the stream fails.
    };
    reset_with({{":method", "GET"}, {":scheme", "https"}}); // No :path.
    reset_with({{":method", "GET"}, {":scheme", "https"}, {":path", ""}});
    reset_with(Client::request("GET", "/", {{"Accept", "*/*"}})); // Uppercase.
    reset_with(Client::request("GET", "/", {{"connection", "keep-alive"}}));
    reset_with(Client::request("GET", "/", {{"te", "gzip"}}));
    reset_with(Client::request("GET", "/", {{"x-padded", " value"}}));
    reset_with(Client::request("GET", "/", {{":unknown", "x"}}));
    reset_with({{":method", "GET"}, {"accept", "*/*"}, {":scheme", "https"}, {":path", "/"}});
    reset_with({{":method", "GET"}, {":method", "GET"}, {":scheme", "https"}, {":path", "/"}});
    // Pseudo-header values an HTTP/1.1 request line couldn't carry: they
    // would reach handlers and the access log (a newline forges a line).
    reset_with(Client::request("GET", "/x\n2026-12-07T00:00:00.000Z INFO  \"GET /forged"));
    reset_with(Client::request("GET", "/a b"));
    reset_with(Client::request("GET", "/a#fragment"));
    reset_with(Client::request("GE T", "/"));
    reset_with(Client::request("GET\r", "/"));
    reset_with({{":method", "GET"}, {":scheme", "1http"}, {":path", "/"}});
    reset_with({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":authority", ""}});
    reset_with({{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":authority", "a b"}});
    reset_with({{":method", "GET"},
                {":scheme", "https"},
                {":path", "/"},
                {":authority", "user@example.com"}});
    reset_with(Client::request("GET", "/", {{"host", "other.example"}})); // Two hosts.
    // A content-length, but END_STREAM on HEADERS: no body.
    reset_with(Client::request("POST", "/echo", {{"content-length", "5"}}));
    // A content-length the body doesn't match.
    {
        Client client{router};
        static_cast<void>(client.connect());
        client.send_request(1, Client::request("POST", "/echo", {{"content-length", "3"}}), "four");
        static_cast<void>(client.read());
        CHECK(client.response(1).reset == ErrorCode::ProtocolError);
    }
}

TEST_CASE("Session takes the host from :authority or Host, as HTTP/1.1 requires one", "[http2]") {
    const Router router = test_router();
    const auto status_of = [&](const std::vector<HeaderField>& fields) {
        Client client{router};
        static_cast<void>(client.connect());
        client.send_request(1, fields);
        static_cast<void>(client.read());
        return client.response(1).status();
    };
    const std::vector<HeaderField> no_authority{
        {":method", "GET"}, {":scheme", "https"}, {":path", "/describe"}};
    CHECK(status_of(no_authority) == "400");
    std::vector<HeaderField> with_host = no_authority;
    with_host.push_back({"host", "example.com"});
    CHECK(status_of(with_host) == "200");
    with_host.push_back({"host", "example.com"});
    CHECK(status_of(with_host) == "400"); // Two Host headers.
    // :authority and a Host that agrees (in any case) is one host.
    CHECK(status_of(Client::request("GET", "/describe", {{"host", "EXAMPLE.com"}})) == "200");
    CHECK(status_of(Client::request("GET", "/describe")) == "200");
}

TEST_CASE("Session trims whitespace around response header values", "[http2]") {
    Router router;
    router.get("/", [](const Request&) {
        Response response = Response::text(Status::Ok, "x");
        response.headers.set("X-Spaced", "  value \t");
        return response;
    });
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(1, Client::request("GET", "/"));
    static_cast<void>(client.read());
    CHECK(client.response(1).get("x-spaced") == "value");
}

TEST_CASE("Session counts only streams and responses as progress", "[http2]") {
    // The event loop times idle and stalled connections from
    // last_progress(): frames that move no request along mustn't reset it.
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    const auto before = client.session().last_progress();
    std::this_thread::sleep_for(2ms);
    client.send(frame(FrameType::Ping, 0, 0, "12345678"));
    client.send(settings());
    client.send(frame(FrameType::WindowUpdate, 0, 0, u32(1000)));
    static_cast<void>(client.read());
    CHECK(client.session().last_progress() == before);
    client.send_request(1, Client::request("GET", "/hello"));
    static_cast<void>(client.read());
    CHECK(client.session().last_progress() > before);
}

TEST_CASE("Session ignores priorities, except a stream depending on itself", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    // HEADERS with a priority on stream 1 (exclusive, weight 16): served.
    std::string fields = u32(0x8000'0000U | 0U) + std::string(1, '\x0f');
    client.send(frame(FrameType::Headers, end_headers | end_stream | priority, 1,
                      fields + client.block(Client::request("GET", "/hello"))));
    // A PRIORITY frame for an idle stream: allowed, and ignored.
    client.send(frame(FrameType::Priority, 0, 7, u32(1) + std::string(1, '\x0f')));
    // HEADERS on stream 3 that depends on stream 3: a stream error.
    fields = u32(3) + std::string(1, '\x0f');
    client.send(frame(FrameType::Headers, end_headers | end_stream | priority, 3,
                      fields + client.block(Client::request("GET", "/hello"))));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "hello");
    CHECK(client.response(3).reset == ErrorCode::ProtocolError);
    CHECK(client.goaways().empty());
}

TEST_CASE("Session treats closed and refused streams as RFC 9113 says", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send_request(3, Client::request("GET", "/hello"));
    static_cast<void>(client.read());
    // DATA on the finished stream: a stream error.
    client.send(frame(FrameType::Data, end_stream, 3, "x"));
    static_cast<void>(client.read());
    CHECK(client.response(3).reset == ErrorCode::StreamClosed);
    // A lower stream ID than one already used is closed: HEADERS on it is
    // a connection error.
    client.send_request(1, Client::request("GET", "/hello"));
    static_cast<void>(client.read());
    CHECK(client.goaway_code() == ErrorCode::StreamClosed);
}

TEST_CASE("Session treats the server's stream IDs as idle", "[http2]") {
    // Clients open odd IDs only, so an even one below the highest seen was
    // never opened: frames on it are a connection error, as on any idle
    // stream (RFC 9113, section 5.1).
    const Router router = test_router();
    const auto goaway_for = [&](const std::string& bytes) {
        Client client{router};
        static_cast<void>(client.connect());
        client.send_request(3, Client::request("GET", "/hello"));
        static_cast<void>(client.read());
        client.send(bytes);
        static_cast<void>(client.read());
        return client.goaway_code();
    };
    CHECK(goaway_for(frame(FrameType::RstStream, 0, 2, u32(0x8))) == ErrorCode::ProtocolError);
    CHECK(goaway_for(frame(FrameType::WindowUpdate, 0, 2, u32(1))) == ErrorCode::ProtocolError);
    CHECK(goaway_for(frame(FrameType::Data, end_stream, 2, "x")) == ErrorCode::ProtocolError);
}

TEST_CASE("Session refuses streams beyond its concurrency limit", "[http2]") {
    Router router;
    router.post("/", [](const Request&) { return Response::text(Status::Ok, "ok"); });
    Client client{router};
    static_cast<void>(client.connect());
    // 100 requests whose bodies haven't arrived, then one more.
    for (std::uint32_t id = 1; id <= 201; id += 2) {
        client.send(
            frame(FrameType::Headers, end_headers, id, client.block(Client::request("POST", "/"))));
    }
    static_cast<void>(client.read());
    CHECK(client.session().open_streams() == 100);
    CHECK(client.response(201).reset == ErrorCode::RefusedStream);
    CHECK(client.goaways().empty());
}

TEST_CASE("Session closes a connection flooded with CONTINUATION or resets", "[http2]") {
    const Router router = test_router();
    SECTION("CONTINUATION without end") {
        Client client{router};
        static_cast<void>(client.connect());
        client.send(frame(FrameType::Headers, 0, 1, ""));
        for (int i = 0; i < 10; ++i) {
            client.send(frame(FrameType::Continuation, 0, 1, std::string(16000, 'a')));
        }
        static_cast<void>(client.read());
        CHECK(client.goaway_code() == ErrorCode::EnhanceYourCalm);
    }
    SECTION("streams opened only to be reset") {
        Client client{router};
        static_cast<void>(client.connect());
        // Each request waits for a body, so it is still open when reset.
        for (std::uint32_t id = 1; id < 600 && client.goaways().empty(); id += 2) {
            client.send(frame(FrameType::Headers, end_headers, id,
                              client.block(Client::request("POST", "/echo"))));
            client.send(frame(FrameType::RstStream, 0, id, u32(0x8)));
            static_cast<void>(client.read());
        }
        CHECK(client.goaway_code() == ErrorCode::EnhanceYourCalm);
    }
}

// ---- Timeouts and stopping ---------------------------------------------------------

TEST_CASE("Session answers 408 to a request that doesn't arrive in time", "[http2]") {
    const Router router = test_router();
    ServerConfig config;
    config.timeouts.request = 1s;
    Client client{router, config};
    static_cast<void>(client.connect());
    CHECK_FALSE(client.session().next_deadline().has_value());
    client.send(
        frame(FrameType::Headers, end_headers, 1, client.block(Client::request("POST", "/echo"))));
    const auto next = client.session().next_deadline();
    REQUIRE(next.has_value());
    const auto deadline = next.value_or(std::chrono::steady_clock::time_point{});
    CHECK_FALSE(client.session().idle());

    client.session().expire(deadline - 1ms);
    static_cast<void>(client.read());
    CHECK(client.response(1).fields.empty());
    client.session().expire(deadline);
    static_cast<void>(client.read());
    CHECK(client.response(1).status() == "408");
    // The client was still sending: told to stop once the response is out.
    CHECK(client.response(1).reset == ErrorCode::NoError);
    CHECK(client.session().idle());
}

TEST_CASE("Session shuts down gracefully", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(
        frame(FrameType::Headers, end_headers, 1, client.block(Client::request("POST", "/echo"))));
    client.session().shutdown();
    static_cast<void>(client.read());
    CHECK(client.goaway_code() == ErrorCode::NoError);
    CHECK(get32(client.goaways().back().payload) == 1); // The last stream it will serve.
    CHECK_FALSE(client.session().finished());

    // A new stream is ignored; the open one finishes.
    client.send_request(3, Client::request("GET", "/hello"));
    client.send(frame(FrameType::Data, end_stream, 1, "done"));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "done");
    CHECK(client.response(3).fields.empty());
    CHECK(client.session().finished());
}

TEST_CASE("Session keeps nothing for streams opened after its GOAWAY", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(
        frame(FrameType::Headers, end_headers, 1, client.block(Client::request("POST", "/echo"))));
    client.session().shutdown();
    static_cast<void>(client.read());

    // While stream 1 stays open, a client opens thousands more, with DATA
    // and trailers on each: all ignored, and none remembered.
    for (std::uint32_t id = 3; id < 6003; id += 2) {
        client.send(frame(FrameType::Headers, end_headers, id,
                          client.block(Client::request("POST", "/echo"))));
        client.send(frame(FrameType::Data, 0, id, "x"));
        client.send(frame(FrameType::Headers, end_headers | end_stream, id,
                          client.block({{.name = "x-trailer", .value = "t"}})));
    }
    const std::vector<Frame> frames = client.read();
    CHECK(std::ranges::none_of(frames, [](const Frame& f) {
        return f.type == FrameType::RstStream || f.type == FrameType::Headers;
    }));
    CHECK(client.session().resets_remembered() == 0);
    CHECK(client.goaways().size() == 1);

    client.send(frame(FrameType::Data, end_stream, 1, "done"));
    static_cast<void>(client.read());
    CHECK(client.response(1).body == "done");
    CHECK(client.session().finished());
}

TEST_CASE("A second GOAWAY names no later stream than the first", "[http2]") {
    const Router router = test_router();
    Client client{router};
    static_cast<void>(client.connect());
    client.send(
        frame(FrameType::Headers, end_headers, 1, client.block(Client::request("POST", "/echo"))));
    client.session().shutdown();
    client.send_request(3, Client::request("GET", "/hello"));       // Ignored.
    client.send(frame(FrameType::Ping, 0, 1, std::string(8, 'p'))); // A protocol error.
    static_cast<void>(client.read());
    REQUIRE(client.goaways().size() == 2);
    CHECK(get32(client.goaways().front().payload) == 1);
    CHECK(get32(client.goaways().back().payload) == 1);
    CHECK(client.goaway_code() == ErrorCode::ProtocolError);
}
