# cpp_http_server_v2

An HTTP/1.1 and HTTP/2 server and library in modern C++20, written directly against POSIX sockets. It supports keep-alive and pipelining, chunked transfer coding, routing, middleware, conditional requests, range requests, gzip compression, static files and HTTPS, and it runs on macOS (kqueue) and Linux (epoll). HTTP/2, with its HPACK header compression, is implemented here too, and it is optional: the library builds, tests and reads without it.

This is version 2. Version 1 is described in the article [Building an HTTP/1.1 Server in Modern C++20](https://medium.com/@rwatson_86305/building-an-http-1-1-server-in-modern-c-20-2ae2f40a51fa), and its code stays at [github.com/roywatson/cpp_http_server](https://github.com/roywatson/cpp_http_server), unchanged apart from fixes, so the article and its code still match. Start there for the parser, the two I/O models, coroutines, request smuggling, TLS, and how the server was tested, fuzzed and benchmarked. This README covers the whole of version 2, and says what is new.

---

## What's new in version 2

Version 1 ended with a decision. The plan was complete at 1.0.1, and later work, one release at a time, had doubled the library past what a reviewer can read in an afternoon. So version 1 presented the smaller core. Version 2 brings in the next part of that later work, up to and including HTTP/2, and keeps the afternoon read: the largest new feature is a build option.

- **HTTP/2** on the event loops, over TLS (ALPN `h2`) and plain TCP (prior knowledge), on the same port as HTTP/1.1. Handlers don't change. It passes all 146 tests of the [h2spec](https://github.com/summerwind/h2spec) conformance suite over TLS.
- **HTTP/2 is optional.** Configure with `-DHTTP_ENABLE_HTTP2=OFF` and none of it is compiled. HTTP/2 lives in four files, 2,588 lines; without them the library is 8,850 lines, against version 1's 7,575.
- **Large static files are streamed**, in 256 KiB pieces with their `Content-Length`. Twenty clients downloading a 60 MB file took 2.3 GB of memory before, and take 15 MB now.
- **Range requests** for static files (`206 Partial Content`, `416`, `If-Range`), so downloads resume and media players can seek.
- **Certificate renewal without a restart.** `Server::set_tls()` gives new connections a new certificate while open ones keep theirs; the demo server reloads its certificate on `SIGHUP`.
- **Configurable TLS key-exchange groups**, such as turning OpenSSL's post-quantum hybrid off when handshake cost matters more.
- **An acceptor thread on macOS.** kqueue woke every event loop for every new connection; one thread now accepts and deals connections to the loops. With 18 loops, a new connection costs the server 30 µs of CPU instead of version 1's 183 µs.
- **Fixes** to code version 1 also has: an open redirect and a CORS misconfiguration (both also fixed in version 1, as release 1.0.2), `Expect: 100-continue`, a CPU spin on Linux, and more.

---

## Running the project

Requires:

- A C++20 compiler (Apple Clang 15+, Clang 16+ or GCC 13+)
- CMake 3.25+ and Ninja
- zlib, with its headers: part of the macOS SDK; on Debian and Ubuntu, `zlib1g-dev`
- OpenSSL 3.0 or later, with its headers: on macOS `brew install openssl` (found without adding it to your PATH; set `OPENSSL_ROOT_DIR` to use another), on Debian and Ubuntu `libssl-dev`
- Optional: `clang-tidy`, `clang-format`, and LLVM Clang for fuzzing (Apple's Clang and GCC don't ship libFuzzer). On macOS, `brew install llvm` provides all three, and the build finds them without adding them to your PATH.

Catch2 is downloaded automatically at configure time.

```sh
cmake --workflow --preset release
./build/release/app/cpp_http_server        # listens on http://127.0.0.1:8080
```

Run it from the project root, where it finds `www/`, or point `--root` elsewhere. Ctrl-C stops the server gracefully: it stops accepting connections, closes idle ones, and finishes requests in progress, including one still arriving. A second Ctrl-C exits at once. `SIGHUP` reloads the TLS certificate and key; if the new files don't load, the server keeps the ones it has.

| Flag | Default | Meaning |
|---|---|---|
| `--host ADDRESS` | `127.0.0.1` | IPv4 address to listen on; `0.0.0.0` for all interfaces |
| `-p`, `--port PORT` | `8080` | Port to listen on; `0` for any free port |
| `--root DIR` | `www` | Directory to serve files from |
| `--list-dirs` | off | List the files in directories without an `index.html` |
| `--no-gzip` | off | Don't compress responses, even for clients that accept gzip |
| `--tls-cert FILE` | | Serve HTTPS: the certificate chain, PEM (needs `--tls-key`) |
| `--tls-key FILE` | | The certificate's private key, PEM, unencrypted |
| `--tls-groups LIST` | OpenSSL's | The key exchanges HTTPS clients may use, colon-separated, such as `X25519:P-256` |
| `--cors ORIGIN` | | Let scripts from `ORIGIN` read responses; repeat for more origins, or give `*` for any |
| `--io MODEL` | `threads` | `threads`: a thread pool, one connection per worker. `events`: kqueue/epoll event loops, one per thread |
| `-t`, `--threads N` | 2 x cores, at least 4 | With `--io threads`: worker threads |
| `--queue N` | `256` | With `--io threads`: connections waiting for a worker before new ones get `503` |
| `--loops N` | one per core | With `--io events`: event loops, each on its own thread |
| `--max-connections N` | `10000` | With `--io events`: open connections before new ones get `503` |
| `--no-http2` | off | With `--io events`: serve HTTP/1.1 only (in builds with HTTP/2) |
| `--log-level LEVEL` | `info` | `debug`, `info`, `warn` or `error` |
| `--no-access-log` | off | Don't log a line per request |

### Trying it

Open http://127.0.0.1:8080/ in a browser, or in another terminal:

```sh
curl localhost:8080/                       # www/index.html
curl -i localhost:8080/about               # 301 to /about/
curl --path-as-is -i localhost:8080/../README.md   # 403: can't leave www/
curl localhost:8080/hello/Ada              # path parameter
curl "localhost:8080/echo?q=a+b"           # echoes method, query and headers
curl -d 'some data' localhost:8080/echo    # echoes the body too
curl -H 'Transfer-Encoding: chunked' -d 'some data' localhost:8080/echo  # sent chunked
curl --raw localhost:8080/count/3          # a streamed response, chunks shown
curl localhost:8080/css/                   # a listing, if started with --list-dirs
curl --compressed -i localhost:8080/count/100   # gzipped and streamed
curl -I localhost:8080/hello/Ada           # HEAD is served by the GET route
curl -i -r 0-99 localhost:8080/            # 206: the first 100 bytes
curl -i -H "If-Modified-Since: $(date -u '+%a, %d %b %Y %H:%M:%S GMT')" \
     localhost:8080/                       # 304: the cached copy is current
curl -i -X DELETE localhost:8080/echo      # 405 with an Allow header
```

Every response carries a `Server-Timing` header (shown in browsers' developer tools). Started with `--cors https://app.example`, the server also answers CORS preflight requests from that origin:

```sh
curl -i -X OPTIONS -H 'Origin: https://app.example' \
     -H 'Access-Control-Request-Method: POST' localhost:8080/echo   # 204
```

### HTTP/2

HTTP/2 is served by the event loops. Start the server with `--io events`, then:

```sh
curl -i --http2-prior-knowledge localhost:8080/hello/Ada   # HTTP/2 over plain TCP
```

Over HTTPS (below), clients that offer HTTP/2 get it: `curl --http2` and browsers do.

### HTTPS

Make a self-signed certificate for localhost (in `dev-cert/`, which git ignores) and start the server with it:

```sh
scripts/make-dev-cert.sh
./build/release/app/cpp_http_server --io events --tls-cert dev-cert/cert.pem --tls-key dev-cert/key.pem
curl --cacert dev-cert/cert.pem https://localhost:8080/hello/Ada
```

To renew the certificate, replace the files and send `SIGHUP` (`kill -HUP <pid>`). New connections get the new certificate; open ones keep theirs.

macOS's own `curl` (built with LibreSSL 3.3.6) fails TLS 1.3 handshakes with servers using OpenSSL 4, OpenSSL's own test server included. Add `--tls-max 1.2`, or use Homebrew's curl.

---

## Using the library

Routes are registered on an `http::Router` and served by an `http::Server` (see `app/main.cpp`):

```cpp
http::Router router;
router.get("/hello/{name}", [](const http::Request&, const http::PathParams& params) {
    return http::Response::text(http::Status::Ok,
                                std::format("Hello, {}!\n", params.get("name").value_or("")));
});
router.get("/{path...}", http::StaticFiles{"www"});   // everything else

// Layers around every request, outermost first.
router.use(http::server_timing());
router.use(http::cors({.allowed_origins = {"https://app.example"}}));
router.use([](const http::Request& request, http::Next next) {
    http::Response response = next(request);
    response.headers.set("X-Frame-Options", "DENY");
    return response;
});

http::ServerConfig config;
config.io = http::IoModel::Events;   // HTTP/2 too, where it is built in
http::Server server{config, std::move(router)};
server.run();
```

Handler and middleware signatures are checked by concepts at the `get()` or `use()` call, so a wrong lambda fails to compile there, with the concept named in the error. Handlers and middleware are called concurrently from the server's threads, so they must be thread-safe. They don't know which protocol a request came over: an HTTP/2 request reaches the same router as an HTTP/1.1 one, with `request.version` set to `Version::Http2`.

---

## Features

- **HTTP/1.1:** an incremental request parser with size limits and protection against request smuggling, keep-alive and pipelining, `HEAD`, `Expect: 100-continue`, and `400`/`404`/`405`/`408`/`413`/`431`/`501`/`505` errors.
- **HTTP/2:** on the event loops, over TLS and plain TCP on the same port as HTTP/1.1, with HPACK header compression, multiplexed and flow-controlled streams, and defences against CONTINUATION floods and rapid reset (CVE-2023-44487). Optional at build time.
- **Chunked transfer coding:** chunked request bodies are decoded strictly, and handlers can stream a response of unknown length, sent chunked (or ended by closing, for HTTP/1.0). A stream of known length is sent with its `Content-Length` instead.
- **Conditional requests:** `If-None-Match`, `If-Modified-Since`, `If-Match` and `If-Unmodified-Since`, evaluated in RFC 9110's order, answered with `304 Not Modified` or `412 Precondition Failed`.
- **Range requests:** a single byte range of a static file gets `206 Partial Content`, or `416` if it starts past the end, and `If-Range` makes it conditional on the client's copy being current. `http/range.hpp` offers the same to handlers serving their own content.
- **Routing:** path parameters (`/users/{id}`) and catch-alls (`/{path...}`). The most specific route wins. `405` responses carry an `Allow` header.
- **Middleware:** layers around every request (`router.use(...)`), with CORS, `Server-Timing` and compression built in. `cors()` refuses credentials for any origin, the classic CORS misconfiguration.
- **HTTPS:** TLS 1.2 and 1.3 through OpenSSL, on both I/O models, with ALPN, non-blocking handshakes in the event loops, configurable key-exchange groups, and certificate replacement while the server runs.
- **gzip compression:** text-like responses are gzipped for clients that accept it, streamed ones piece by piece, with `Vary` and weakened `ETag`s so caches and revalidation stay correct. Partial content is never gzipped.
- **Static files:** MIME types, `index.html`, redirects that add a trailing slash to directories, and `ETag` and `Last-Modified` validators, so a browser revalidating its cache gets a `304` without the file being read. Files over 256 KiB are streamed, so serving a large file takes no more memory than a small one. Optional directory listings, with untrusted file names escaped. Requests can't leave the document root: `..` segments are refused, and symlinks that point outside the root get `403`.
- **Two I/O models, chosen at startup:** a `std::jthread` pool with blocking sockets, or event loops over non-blocking sockets in which each connection is a C++20 coroutine (see below).
- **Timeouts:** idle connections, a deadline for each whole request (which stops slow-drip clients), and slow readers.
- **Operations:** command-line flags, an asynchronous access log, graceful shutdown on `SIGINT`/`SIGTERM`, and a certificate reload on `SIGHUP`.

---

## What this demonstrates

### A parser that doesn't care how the bytes arrive

`RequestParser` is an incremental state machine over a caller-owned buffer, with `std::string_view` throughout and limits set with designated initializers. The same bytes give the same requests and the same errors whether they arrive in one read or one byte at a time, and a fuzzer checks exactly that. Chunked framing is strict where leniency would let a proxy and the server disagree about where a request ends: both `Transfer-Encoding` and `Content-Length`, bare line endings in chunked framing, and malformed chunk extensions all get `400`. Trailers never merge into the headers.

### Two I/O models, side by side

Both models share the parser, router, response serializer and timeout rules, and the same integration tests run against both.

- **Threads:** an accept loop hands each connection to an `http::ThreadPool`. A worker serves the connection's requests one after another, with blocking I/O, until it closes or goes idle. Handlers may block. A full queue gets `503` with `Retry-After`.
- **Events:** each of `ServerConfig::loops` threads runs a reactor (`detail::EventLoop`); a connection stays on the loop it was given. A `Poller` (kqueue or epoll, chosen at build time, with no virtual calls) reports which sockets are ready. Thousands of idle connections cost memory rather than threads, but a slow handler stalls every connection on its loop.

With few clients the two are close. With many, the event loops are 2.5 to 4 times faster, because the thread pool has to give up keep-alive once clients outnumber workers. The thread pool stays the default, because it is the safe choice for handlers that block. HTTP/2 is served by the event loops only: a worker serving one connection would handle its streams one after another, losing what HTTP/2 is for.

### Coroutines instead of a hand-written state machine

Each event-loop connection is a coroutine written top to bottom like the blocking code: read a request, handle it, send the response, repeat. Where blocking code would wait, it does `co_await wait(connection, interest, deadline)`, and the loop resumes it when the socket is ready or the deadline passes. All deadlines are kept in one ordered set, which tells the loop how long it may sleep. `Task<T>` is a small lazy coroutine type with symmetric transfer and exceptions carried to the awaiter.

Symmetric transfer avoids growing the stack only when the compiler emits a tail call, which GCC skips below `-O2`. A long run of pipelined requests that never has to wait could therefore overflow the stack, so a connection yields to the loop after any request it served without waiting. A test covers this.

### HTTP/2 without touching the handlers

An HTTP/2 connection carries many requests at once, in streams, with its own framing, header compression and flow control. `http2::Session` implements one connection's protocol with no I/O at all: bytes in, bytes out, requests to the router and responses back. The event loop only moves bytes and keeps time, so the session is tested, and fuzzed, by feeding it frames. HPACK, including its Huffman code, is implemented here rather than taken from a library.

The event loop recognizes HTTP/2 from the TLS handshake (ALPN) or, over plain TCP, from the connection preface, which no HTTP/1.x request line can start with, and then hands the connection to the session. Handlers, middleware and the router see ordinary `Request` and `Response` values. The defences are in the session: request bodies on one connection are held to one HTTP/1.1 connection's worth of memory, header blocks to the header size limit, and floods of CONTINUATION frames or rapidly reset streams end the connection.

### A large feature as a build option

Version 1's lesson was that features, each reasonable on its own, add up to a codebase nobody can read in an afternoon. Version 2's answer is to make the largest feature optional. With `HTTP_ENABLE_HTTP2=OFF`:

- `hpack.cpp`, `http2.cpp`, their tests and their fuzzers aren't compiled, and the library contains no HTTP/2 code.
- Only the event loop differs: its HTTP/2 functions and the two places that call them sit behind one `#if`. The router, handlers, middleware and thread pool never knew about HTTP/2.
- CMake generates `http/config.hpp`, so a program using the library sees the same setting as the library was built with. Asking for HTTP/2 from a build without it is refused at startup, and including its headers fails to compile, naming the option.
- The `core` preset builds and tests this configuration, so both stay verified.

### One event loop per core

On Linux, every loop accepts from the same non-blocking listening socket, and `EPOLLEXCLUSIVE` wakes one loop per connection; a busy loop is late to the race and naturally takes fewer. kqueue has no such flag, so on macOS every loop woke for every connection and all but one failed to accept. There, a thread of its own accepts each connection and deals it to the loops in turn, waking only the one that gets it. Poller registrations use tokens that are never reused, so a stale event can't reach a new connection that got the same descriptor.

### Shared state hiding in the standard library

Benchmarking HTTP/2 with 18 loops found each request costing 27 µs of server CPU, against 2.1 µs on one loop. The threads were queued on a lock: libc++ formats times through `strftime`, which takes a process-wide lock, and the `Date` header was formatted for every response. Each thread now formats it once a second. HTTP/2 throughput at 18 loops tripled, from about 0.5 to 1.65 million requests a second.

### Load shedding and graceful shutdown

As in Tomcat's blocking connector, the thread pool answers `Connection: close` while connections are waiting for a worker, so idle keep-alive clients can't starve new ones. Only saturation triggers it: a momentarily non-empty queue caused needless reconnects, and measuring the right thing raised connection reuse from 53% to 99%. A connection mid-TLS-handshake, or with a request's first TLS record still arriving, isn't counted as idle.

`Server::stop()` is async-signal-safe: it sets an atomic flag and writes one byte to each event loop's wake-up socket (the self-pipe trick). `run()` closes the listener as soon as it stops accepting, so late clients are refused at once rather than left waiting. An HTTP/2 connection gets a `GOAWAY`, and its open streams finish.

### Static files that stay inside the root

Paths are checked lexically first (`..`, hidden files, NUL bytes), then canonicalized and compared with the root element by element, so `/srv/www2` doesn't count as inside `/srv/www`. Validators come from file metadata, so a `304` costs a `stat()` rather than a read. Large files are streamed with their size declared, and a stream that breaks its declared size abandons the connection rather than send a response the client would misread.

### Caching that survives compression

Compressed responses carry `Vary: Accept-Encoding` exactly when the answer depends on it, and strong `ETag`s become weak, because gzipped bytes are a different representation. Revalidation still gets a `304`, and `If-Match` correctly refuses a compressed variant's tag. Byte ranges count bytes of the file as stored, so a `206` is never gzipped, and a gzipped response stops offering ranges.

### TLS behind one small interface

Both I/O models read and write through `detail::Transport`, which is a plain socket or a socket with an OpenSSL session, so the HTTP code is identical for HTTP and HTTPS and neither model knows about OpenSSL. A custom BIO over `Socket` keeps `MSG_NOSIGNAL`, so a departed client can't kill the process with `SIGPIPE`. The handshake happens on the first read, so a stalled handshake is timed out like an idle connection. Whether to offer HTTP/2 is decided per connection, so one certificate context serves both I/O models and survives a certificate swap. The public headers don't include OpenSSL's.

### Design at a glance

| Component | What it shows |
|---|---|
| `Socket`, `Listener` | RAII over file descriptors, move-only types, `std::error_code` for expected failures and exceptions for setup errors |
| `RequestParser` | an incremental state machine over a caller-owned buffer, `std::string_view` throughout, limits set with designated initializers |
| `Router` | concepts that constrain handler signatures, type erasure, specificity ranking, a middleware chain that allocates nothing per request |
| `ThreadPool` | `std::jthread` and `std::stop_token`, `condition_variable_any` waits that respond to stop requests, a move-only task type |
| `Poller` | one interface over kqueue and epoll, with the backend chosen at build time (no virtual calls), level-triggered events, and tokens that are never reused |
| `Task<T>` | a lazy coroutine type: promise types, symmetric transfer between awaiting tasks, exceptions carried to the awaiter, a frame owned and freed by its `Task` |
| `EventLoop` | non-blocking I/O with one coroutine per connection, a custom awaitable that suspends on readiness or a deadline, backpressure on pipelining clients, deadlines in an ordered set |
| `http2::Session`, `hpack` | a protocol with no I/O: frames, streams, flow control and header compression as pure input and output, tested and fuzzed without sockets |
| `Server` | the self-pipe trick, load shedding and backpressure, an acceptor thread where kqueue needs one, and certificate replacement under a lock taken once per connection |
| `Transport`, `TlsContext` | TLS behind one interface for both I/O models, a custom BIO, ALPN decided per connection, OpenSSL kept out of the public headers |
| `Logger` | batched writes on a background thread, never blocking the caller, dropping lines rather than slowing the server |

---

## Incorporating this into your project

For a production service, a mature server or library (nginx or Envoy in front, or Boost.Beast, Drogon or cpp-httplib inside your program) is the better choice. This project is most useful as a reference, and several pieces are small and self-contained enough to adapt:

- **`include/http/request_parser.hpp`, `src/request_parser.cpp`** - an incremental HTTP/1.1 parser with limits and strict chunked decoding
- **`include/http/hpack.hpp`, `src/hpack.cpp`** - HPACK (RFC 7541): an encoder, a decoder and the Huffman code, with no other dependencies
- **`include/http/http2.hpp`, `src/http2.cpp`** - an HTTP/2 server session without I/O, which any event loop or thread could drive
- **`include/http/poller.hpp`, `src/poller_kqueue.cpp`, `src/poller_epoll.cpp`** - one interface over kqueue and epoll
- **`include/http/task.hpp`** - a minimal lazy coroutine task with symmetric transfer
- **`include/http/thread_pool.hpp`** - a bounded thread pool with cooperative shutdown and a saturation check
- **`include/http/conditional.hpp`, `include/http/http_date.hpp`, `include/http/range.hpp`** - RFC 9110 preconditions, entity tags, HTTP dates and byte ranges, usable by any handler
- **`src/static_files.cpp`** - document-root containment that checks path elements, not strings

The library builds as a static library, `http_core`, that the server and tests link against. Add `-DHTTP_ENABLE_HTTP2=OFF` to leave HTTP/2 out.

---

## Building and testing

Every check runs locally through CMake presets. A workflow preset configures, builds and runs the tests in one command:

```sh
cmake --workflow --preset debug     # Debug build + tests
cmake --workflow --preset release   # Release build + tests
cmake --workflow --preset asan      # AddressSanitizer + UndefinedBehaviorSanitizer
cmake --workflow --preset tsan      # ThreadSanitizer
cmake --workflow --preset core      # ASan + UBSan, built without HTTP/2
cmake --workflow --preset tidy      # Build with clang-tidy (warnings are errors)
```

Formatting:

```sh
cmake --build --preset debug --target format        # reformat in place
cmake --build --preset debug --target format-check  # fail on unformatted code
```

Each preset builds into `build/<preset>/`. The server binary is `build/<preset>/app/cpp_http_server`.

There are 354 unit, integration and stress tests (302 without HTTP/2), plus a replay of each fuzzer's corpus. The server and stress tests run against both I/O models, under ASan, UBSan and TSan, on macOS (Clang) and Linux (GCC). The build has no warnings with `-Wall -Wextra -Wpedantic -Wconversion -Wshadow` and more, as errors. The tests cover:

- the parser, including split reads, limits, chunked framing, `100 Continue` and every refusal
- HPACK, including its Huffman code and table limits, and the HTTP/2 session: frames, streams, flow control, the defences, and timeouts
- routing, middleware, CORS and `Server-Timing`
- dates, entity tags, conditional requests and byte ranges
- compression, checked with zlib's own decoder
- static files, streaming, listings and path containment
- both I/O models end to end: keep-alive, pipelining, timeouts, slow readers, load shedding and shutdown, and HTTP/2 over TLS and plain TCP
- TLS: loading errors, TLS 1.2 and 1.3, ALPN, key-exchange groups, replacing the certificate while clients connect, large bodies, close_notify, plain HTTP to the TLS port, stalled handshakes
- a build without HTTP/2: refusing to be asked for it, and answering HTTP/2 clients as HTTP/1.1
- stress: hostile clients chosen at random, and stopping under load

### HTTP/2 conformance

[h2spec](https://github.com/summerwind/h2spec) checks a server against the HTTP/2 and HPACK specifications. Against the event loops:

```sh
./build/release/app/cpp_http_server --io events --tls-cert dev-cert/cert.pem --tls-key dev-cert/key.pem &
h2spec -h 127.0.0.1 -p 8080 -t -k      # 146 tests, 146 passed
```

Over plain TCP, 145 of the 146 pass. The one left sends a broken preface and expects an HTTP/2 error, but without TLS a broken preface is just bytes that aren't HTTP/2, so the server reads them as HTTP/1.1.

### Fuzzing

Needs LLVM Clang (see the requirements above):

```sh
cmake --workflow --preset fuzz                     # each fuzzer for 60 s
cmake --preset fuzz -DHTTP_FUZZ_SECONDS=300        # longer runs
build/fuzz/fuzz/request_parser_fuzz -help=1        # or run one by hand
```

Eight fuzzers cover the code that reads untrusted input, each checking properties rather than just "doesn't crash":

- `request_parser`: arbitrary bytes, parsed in one piece and in random chunks, must give the same requests and errors. Requests that do get through must respect the limits, and no request may carry `Transfer-Encoding` or mismatched `Content-Length` values (request smuggling). Each decoded body, re-encoded with the server's chunk encoder, must parse back to the same bytes.
- `url`: percent-encoding round-trips, and query decoding agrees with path decoding.
- `static_files`: no path, however strange, serves a file outside the root or a hidden file, or lists one in a directory listing, including in the later pieces of a streamed file.
- `conditional`: dates and entity tags that parse format back to themselves, and no garbled `If-*` header produces a `304` or passes a precondition.
- `compression`: any bytes, gzipped whole or streamed in fuzzer-chosen pieces, decode back exactly with zlib's own decoder, and each flushed piece decodes as soon as it arrives. `Accept-Encoding` gives the same answer whatever the order of its elements.
- `range`: a range that parses lies within the file and parses back to itself when written out.
- `hpack`: Huffman coding round-trips exactly, header blocks decode or fail cleanly without the table outgrowing its size, and what decodes encodes back to the same fields.
- `http2`: any frames, fed to a session in fuzzer-chosen pieces, get only whole, well-formed frames back, whose header blocks a client can decode, and an idle session finishes after a shutdown. It found undefined behaviour in the HPACK integer decoder within its first minute, now fixed and kept in the corpus.

Inputs that once failed are kept in `fuzz/corpus/` with the seeds, and every other preset replays that corpus as ordinary tests, with any compiler. For version 2, each fuzzer ran for 5 minutes with no failures.

### Linux

Linux (GCC, epoll backend) is checked in Docker:

```sh
scripts/linux-test.sh                # debug and asan presets
scripts/linux-test.sh tsan release core   # any presets
```

There is no hosted CI, by design: every check is one documented local command. Portfolio projects are updated rarely, and CI that nobody maintains tends to rot.

### Benchmarks

```sh
scripts/bench.sh                 # both I/O models with ApacheBench, median of 3 runs
scripts/wrk-bench.sh             # HTTP and HTTPS with wrk, and server CPU per request
scripts/h2-bench.sh              # HTTP/2 against HTTP/1.1, with h2load and wrk
scripts/scaling.sh               # event loops: throughput by loop count
```

Measured on an Apple M5 Pro (18 cores) with the clients on the same machine, release builds, each comparison taking turns build by build over three rounds. Server CPU time per request is the steadier measure; requests a second depend on what the clients left over.

**Version 2 against version 1** (wrk; requests a second, and server CPU per request):

| Scenario | Loops | v1 HTTP | v2 HTTP | v1 HTTPS | v2 HTTPS |
|---|--:|--:|--:|--:|--:|
| Keep-alive | 1 | 187k, 5.3 µs | 241k, 4.1 µs | 118k, 8.4 µs | 142k, 7.0 µs |
| Pipelined ×16 | 1 | 287k, 3.5 µs | 447k, 2.2 µs | 173k, 5.7 µs | 220k, 4.5 µs |
| New connection per request | 1 | 33k, 14.0 µs | 35k, 13.0 µs | 7.8k, 127 µs | 7.9k, 125 µs |
| Keep-alive | 18 | 187k, 19.9 µs | 222k, 13.6 µs | 171k, 27.4 µs | 176k, 24.6 µs |
| Pipelined ×16 | 18 | 425k, 32.9 µs | 604k, 24.4 µs | 343k, 32.7 µs | 402k, 21.9 µs |
| New connection per request | 18 | 25k, 183 µs | 33k, 30 µs | 17k, 472 µs | 18k, 245 µs |

Version 2 costs less server CPU in every scenario but one, new connections on one loop, where the two are level. With 18 loops, a new connection costs a sixth of version 1's CPU over HTTP and half over HTTPS, and a third more of them are served a second: the acceptor thread on macOS. Kept-alive requests cost a quarter to a third less, from formatting the `Date` header once a second.

**HTTP/2 against HTTP/1.1** (h2load and wrk):

| Scenario | Loops | HTTP | HTTPS |
|---|--:|--:|--:|
| HTTP/1.1 keep-alive | 1 | 236k, 4.2 µs | 136k, 7.3 µs |
| HTTP/2, 1 stream | 1 | 204k, 4.9 µs | 159k, 6.2 µs |
| HTTP/2, 16 streams | 1 | 746k, 1.3 µs | 684k, 1.5 µs |
| HTTP/1.1 keep-alive | 18 | 192k, 16.6 µs | 170k, 25.2 µs |
| HTTP/2, 1 stream | 18 | 213k, 17.8 µs | 181k, 23.5 µs |
| HTTP/2, 16 streams | 18 | 1580k, 2.5 µs | 1478k, 2.7 µs |

One request at a time, HTTP/2 costs about what HTTP/1.1 does. With 16 in flight on each connection, the framing and the TLS records are shared among them, and one core serves about three quarters of a million requests a second.

**The build option costs nothing.** Built with `HTTP_ENABLE_HTTP2=OFF`, the server measures the same for HTTP/1.1 as with HTTP/2 built in, and with it built in, HTTP/2 measures the same as before it was made optional: the differences go both ways and are within what repeated runs of one build show.

These are loopback numbers with the clients competing for the same cores. They compare builds and protocols with each other; they don't predict throughput on a network.

---

## Project structure

```
include/http/   public headers
src/            library implementation (http_core)
app/            server executable: options, signal handling, example routes
tests/          Catch2 unit, integration and stress tests
fuzz/           libFuzzer targets, seed corpora and a dictionary
www/            sample static site served by the app
scripts/        benchmark scripts, Linux check (Docker), dev certificate
cmake/          build helpers (warnings, sanitizers, clang-tidy, formatting, http/config.hpp)
```

---

## Tech stack

| | |
|---|---|
| Language | C++20 |
| Build | CMake 3.25+ (presets and workflow presets), Ninja |
| Compilers | Apple Clang, LLVM Clang, GCC 13+ |
| Platforms | macOS (kqueue), Linux (epoll) |
| Protocols | HTTP/1.1, HTTP/2 with HPACK (implemented here, optional) |
| TLS | OpenSSL 3.0+ (tested with 3.0 and 4.x) |
| Compression | zlib |
| Tests | Catch2 v3, fetched at configure time; h2spec for HTTP/2 conformance |
| Analysis | ASan, UBSan, TSan, libFuzzer, clang-tidy, clang-format |
| Benchmarks | ApacheBench, wrk and h2load, scripted |

---

## About

Roy Watson has spent more than 30 years building systems where reliability is not optional. He programmed the propellant management system for NASA's Delta launch vehicles, built radiation detection software for Los Alamos and Sandia National Laboratories, and developed embedded vision systems for IBM's autonomous vehicle research. That background shapes how he approaches code that changes real systems: assume things will fail, decide deliberately what happens when they do, and test until the behaviour is pinned down.

He works across the stack, from back-end services and networking code like this to the mobile apps that talk to them, and when performance work requires dropping into C/C++, SIMD intrinsics, or custom memory management, he does not hand it off. Recent clients include the New York Public Library, Auddia, Bechtel, and Goodyear, and his own published apps have accumulated more than 275,000 downloads across Android and iOS.

He studied Physics and Mathematics at Purdue University and is a member of Mensa International.

This project is part of a series of public examples. Most of the series covers Android and Compose Multiplatform, beginning with [Android Custom Theme](https://github.com/roywatson/android_custom_theme) and [Compose Multiplatform Custom Theme](https://github.com/roywatson/cmp_custom_theme), and including [Android BLE Tools](https://github.com/roywatson/android_ble_tools). [Docker Cleaner](https://github.com/roywatson/docker_cleaner) moves to developer tooling in Go. [cpp_http_server](https://github.com/roywatson/cpp_http_server) goes down to the socket level: an HTTP server in modern C++, with two concurrency models, TLS, and the testing it takes to trust them. This second version adds HTTP/2, and shows how to grow a codebase without losing the reader.

Questions, corrections, or suggestions are welcome. Reach out through [roywatson.dev](https://www.roywatson.dev) or directly at rwatson@roywatson.com.

Available for contract and full-time engagements - [roywatson.dev](https://www.roywatson.dev)

[roywatson.dev](https://www.roywatson.dev) | [linkedin.com/in/roywatson3](https://linkedin.com/in/roywatson3) | [github.com/roywatson](https://github.com/roywatson)

This project is released under the [MIT License](LICENSE).
