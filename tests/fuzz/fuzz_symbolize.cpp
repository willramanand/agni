// Panic-trace log parser harness (H1.6b, history.md#debug-sanitizers "H1.6 slices"). `crux
// symbolize` reads an untrusted log, an untrusted executable and the symbolizer's output:
// ScanTrace, RewriteTrace and ExecutableBuildId must never crash, hang or read past their
// bounds.
//
// Input = log bytes, then optionally the line `--crux-symbolizer--` and fake symbolizer output.
// The whole input is also parsed as an executable image. Contract checked per input:
// - frames <= SymbolizeLimits::kFrames, each frame's span inside the log;
// - nothing resolved -> the rewritten log equals the log, byte for byte;
// - no frames -> the rewritten log equals the log.
//
// With CRUX_LIBFUZZER this is a libFuzzer target (Linux, CRUX_FUZZ=ON). Without it a replay main
// runs every file of the given directories (ctest fuzz-replay-symbolize over tests/fuzz/h1/).

#include "cli/SymbolizeSupport.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

namespace {
void require(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "fuzz_symbolize: %s\n", what);
        std::abort();
    }
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    namespace Cli = Agni::Cli;
    const std::string_view input(reinterpret_cast<const char*>(data), size);
    constexpr std::string_view separator = "\n--crux-symbolizer--\n";
    const auto split = input.find(separator);
    const auto log = input.substr(0, split);
    const auto output = split == std::string_view::npos ? std::string_view()
                                                        : input.substr(split + separator.size());
    const auto scan = Cli::ScanTrace(log);
    require(scan.m_Frames.size() <= Cli::SymbolizeLimits::k_Frames, "frame bound");
    size_t previous = 0;
    for (const auto& frame : scan.m_Frames) {
        require(frame.m_Begin >= previous && frame.m_Begin < frame.m_End && frame.m_End <= log.size(),
                "frame span");
        previous = frame.m_End;
    }
    bool resolved = true;
    const auto rewritten = Cli::RewriteTrace(log, scan, output, resolved);
    require(resolved || rewritten == log, "unresolved rewrite changed the log");
    require(!scan.m_Frames.empty() || rewritten == log, "frameless rewrite changed the log");
    const auto id = Cli::ExecutableBuildId(input);
    require(id.size() % 2 == 0, "build id hex");
    return 0;
}

#ifndef CRUX_LIBFUZZER
int main(int argc, char** argv) {
    size_t files = 0;
    try {
        for (int i = 1; i < argc; ++i) {
            for (const auto& entry : std::filesystem::recursive_directory_iterator(argv[i])) {
                if (!entry.is_regular_file()) {
                    continue;
                }
                std::ifstream in(entry.path(), std::ios::binary);
                const std::string text{std::istreambuf_iterator<char>(in), {}};
                LLVMFuzzerTestOneInput(reinterpret_cast<const uint8_t*>(text.data()), text.size());
                ++files;
            }
        }
    } catch (const std::exception& error) {
        // Same contract as a libFuzzer crash: an escaped exception fails the replay.
        std::fprintf(stderr, "fuzz_symbolize: input %zu escaped: %s\n", files + 1, error.what());
        return 1;
    }
    std::printf("fuzz_symbolize: %zu inputs\n", files);
    return files ? 0 : 1;
}
#endif
