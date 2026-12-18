// Fuzzes StaticFiles with arbitrary paths and checks that nothing outside
// the root, and no hidden file, is ever served.
//
// A scratch directory is set up once:
//
//     <tmp>/secret.txt          outside the root
//     <tmp>/www/index.html      inside
//     <tmp>/www/a/b.txt         inside
//     <tmp>/www/.env            hidden
//     <tmp>/www/.private/x.txt  in a hidden directory
//     <tmp>/www/big.bin         inside, large enough to be streamed
//     <tmp>/www/.big            hidden, streamed
//     <tmp>/big-secret.txt      outside the root, streamed
//     <tmp>/www/big-out  ->  ../big-secret.txt
//     <tmp>/www/out.txt  ->  ../secret.txt   (a symlink leading out)
//     <tmp>/www/up       ->  ..              (a directory symlink leading out)
//     <tmp>/www/list/                        no index: listed
//     <tmp>/www/list/c.txt
//     <tmp>/www/list/.hidden-<token>
//     <tmp>/www/list/.hidden-dir-<token>/
//     <tmp>/www/list/out-<token>  ->  ../../secret.txt
//     <tmp>/www/list/up-<token>   ->  ../..
//
// Every file outside the root or hidden contains a random token, made anew
// each run, so a response body containing it means the protection failed.
// Directory listings are on, and the names a listing must leave out
// contain the token too, so listing them counts as a failure as well.
// (A fixed word wouldn't do: the fuzzer can put it in the path, and some
// responses, such as redirects, repeat the path.)
//
// Files over 256 KiB are streamed rather than read whole, so the large
// ones exercise that path too. Their token is at the end, past the first
// piece, and a streamed body is read to its end, which must come at
// exactly its stated size.

#include "check.hpp"

#include "http/request.hpp"
#include "http/response.hpp"
#include "http/router.hpp"
#include "http/static_files.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

using http::fuzz::check;

void write_file(const fs::path& file, std::string_view content) {
    std::ofstream{file, std::ios::binary} << content;
}

/// Larger than the size StaticFiles streams from (256 KiB).
constexpr std::size_t large_file_size = std::size_t{300} * 1024;

/// A large file's content: filler, then `tail` at the end.
[[nodiscard]] std::string large_content(std::string_view tail) {
    std::string content(large_file_size - tail.size(), 'x');
    content += tail;
    return content;
}

[[nodiscard]] std::string random_token() {
    std::random_device random;
    return std::format("{:08x}{:08x}{:08x}", random(), random(), random());
}

/// Creates the scratch directory described above and returns its path.
[[nodiscard]] fs::path create_sandbox(const std::string& token) {
    std::string pattern = (fs::temp_directory_path() / "static_files_fuzz.XXXXXX").string();
    if (::mkdtemp(pattern.data()) == nullptr) {
        std::abort();
    }
    const fs::path dir = pattern;
    const fs::path root = dir / "www";
    fs::create_directories(root / "a");
    write_file(dir / "secret.txt", "outside the root " + token);
    write_file(root / "index.html", "index");
    write_file(root / "a" / "b.txt", "b");
    write_file(root / ".env", "hidden " + token);
    fs::create_directories(root / ".private");
    write_file(root / ".private" / "x.txt", "in a hidden directory " + token);
    write_file(root / "big.bin", large_content("end"));
    write_file(root / ".big", large_content("hidden " + token));
    write_file(dir / "big-secret.txt", large_content("outside the root " + token));
    fs::create_symlink("../big-secret.txt", root / "big-out");
    fs::create_symlink("../secret.txt", root / "out.txt");
    fs::create_directory_symlink("..", root / "up");
    fs::create_directories(root / "list");
    write_file(root / "list" / "c.txt", "c");
    write_file(root / "list" / (".hidden-" + token), "hidden " + token);
    fs::create_directories(root / "list" / (".hidden-dir-" + token));
    fs::create_symlink("../../secret.txt", root / "list" / ("out-" + token));
    fs::create_directory_symlink("../..", root / "list" / ("up-" + token));
    return dir;
}

/// The scratch directory and a StaticFiles serving it, removed at exit.
/// Members are initialized in order: the token, then the files using it,
/// then the handler, which needs its root to exist.
class Sandbox {
public:
    Sandbox()
        : token_{random_token()}
        , dir_{create_sandbox(token_)}
        , files_{dir_ / "www", {.directory_listing = true}} {}

    ~Sandbox() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }

    Sandbox(const Sandbox&) = delete;
    Sandbox& operator=(const Sandbox&) = delete;
    Sandbox(Sandbox&&) = delete;
    Sandbox& operator=(Sandbox&&) = delete;

    [[nodiscard]] const http::StaticFiles& files() const noexcept { return files_; }
    [[nodiscard]] const std::string& token() const noexcept { return token_; }

private:
    std::string token_;
    fs::path dir_;
    http::StaticFiles files_;
};

} // namespace

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    static const Sandbox sandbox;

    // The path parameter as the router would capture it: the decoded path
    // after the route's prefix, which may hold any bytes.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): libFuzzer's interface
    const std::string path{reinterpret_cast<const char*>(data), size};
    http::Request request;
    request.path = "/" + path;
    request.target = request.path;
    http::PathParams params;
    params.add("path", path);

    const http::Response response = sandbox.files()(request, params);
    std::string body = response.body;
    if (response.stream) {
        check(response.body.empty(), "a streamed response has no body besides its stream");
        while (std::optional<std::string> piece = response.stream()) {
            body += *piece;
        }
        check(!response.stream_size || body.size() == *response.stream_size,
              "a stream produces exactly its stated size");
    }
    check(body.find(sandbox.token()) == std::string::npos,
          "nothing outside the root or hidden is served or listed");
    return 0;
}
