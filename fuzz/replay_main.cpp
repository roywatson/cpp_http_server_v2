// Runs a fuzz target over saved inputs, without libFuzzer, so that builds
// with any compiler test the seed corpus and every input that once found a
// bug.
//
// Usage: <target>_replay FILE_OR_DIRECTORY...
// Each directory is read as a corpus: every regular file in it is an input.
// A path that doesn't exist, or a file that can't be read, is an error: a
// renamed corpus must fail the test, not replay nothing.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string_view>
#include <vector>

// NOLINTNEXTLINE(readability-identifier-naming): libFuzzer's entry point
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

namespace fs = std::filesystem;

namespace {

int replay(std::span<char*> args) {
    std::vector<fs::path> inputs;
    for (const char* arg : args) {
        const fs::path path{arg};
        if (fs::is_directory(path)) {
            for (const auto& entry : fs::directory_iterator{path}) {
                if (entry.is_regular_file()) {
                    inputs.push_back(entry.path());
                }
            }
        } else if (fs::is_regular_file(path)) {
            inputs.push_back(path);
        } else {
            std::cerr << "error: " << path.string() << " is not a file or directory\n";
            return 1;
        }
    }
    std::ranges::sort(inputs); // A stable order, so output is comparable.

    for (const fs::path& input : inputs) {
        std::ifstream file{input, std::ios::binary};
        if (!file) {
            std::cerr << "error: can't read " << input.string() << '\n';
            return 1;
        }
        const std::vector<char> bytes{std::istreambuf_iterator<char>{file}, {}};
        std::vector<std::uint8_t> data(bytes.begin(), bytes.end());
        static_cast<void>(LLVMFuzzerTestOneInput(data.data(), data.size()));
    }
    std::cout << inputs.size() << " inputs ran without failing\n";
    // No inputs means the corpus went missing: fail rather than pass vacuously.
    return inputs.empty() ? 1 : 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return replay(std::span{argv, static_cast<std::size_t>(argc)}.subspan(1));
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
