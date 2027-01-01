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
// With AGNI_LIBFUZZER this is a libFuzzer target (Linux, AGNI_FUZZ=ON). Without it a replay main
// runs every file of the given directories (ctest fuzz-replay-symbolize over tests/fuzz/h1/).

#include "cli/SymbolizeSupport.hpp"
#include "platform/Files.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{
void Require(bool condition, const char* what)
{
    if (!condition)
    {
        std::fprintf(stderr, "fuzz_symbolize: %s\n", what);
        std::abort();
    }
}
} // namespace

extern "C" auto LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) -> int
{
    namespace Cli = Agni::Cli;
    std::string inputText(size, '\0');
    if (size > 0)
    {
        std::memcpy(inputText.data(), data, size);
    }
    const std::string_view k_Input(inputText);
    constexpr std::string_view k_Separator = "\n--crux-symbolizer--\n";
    const auto k_Split = k_Input.find(k_Separator);
    const auto k_Log = k_Input.substr(0, k_Split);
    const auto k_Output =
        k_Split == std::string_view::npos ? std::string_view() : k_Input.substr(k_Split + k_Separator.size());
    const auto k_Scan = Cli::ScanTrace(k_Log);
    Require(k_Scan.m_Frames.size() <= Cli::SymbolizeLimits::k_Frames, "frame bound");
    size_t previous = 0;
    for (const auto& frame : k_Scan.m_Frames)
    {
        Require(frame.m_Begin >= previous && frame.m_Begin < frame.m_End && frame.m_End <= k_Log.size(), "frame span");
        previous = frame.m_End;
    }
    bool resolved = true;
    const auto k_Rewritten = Cli::RewriteTrace(k_Log, k_Scan, k_Output, resolved);
    Require(resolved || k_Rewritten == k_Log, "unresolved rewrite changed the log");
    Require(!k_Scan.m_Frames.empty() || k_Rewritten == k_Log, "frameless rewrite changed the log");
    const auto k_Id = Cli::ExecutableBuildId(k_Input);
    Require(k_Id.size() % 2 == 0, "build id hex");
    return 0;
}

#ifndef AGNI_LIBFUZZER
namespace
{
void CheckIncompleteRecords()
{
    namespace Cli = Agni::Cli;
    constexpr std::string_view k_OneFrame = "panic\nagni-frame 0 0x1044\n";
    const auto k_OneScan = Cli::ScanTrace(k_OneFrame);
    for (const std::string_view k_Bad : {"only_fn", "only_fn\n", "only_fn\n\n", "only_fn\n   \r\n"})
    {
        bool resolved = true;
        const auto k_Out = Cli::RewriteTrace(k_OneFrame, k_OneScan, k_Bad, resolved);
        Require(!resolved && k_Out == k_OneFrame, "incomplete record resolved");
    }
    constexpr std::string_view k_TwoFrames = "panic\nagni-frame 0 0x1044\nagni-frame 1 0x1073\n";
    const auto k_TwoScan = Cli::ScanTrace(k_TwoFrames);
    bool resolved = false;
    const auto k_Mixed = Cli::RewriteTrace(k_TwoFrames, k_TwoScan, "missing_loc\n\nbar\nsrc/a.agni:10:1\n", resolved);
    Require(resolved, "complete second frame not resolved");
    Require(k_Mixed == "panic\nagni-frame 0 0x1044\n  #0 bar at src/a.agni:10:1\n",
            "mixed incomplete rewrite mismatch");

    resolved = false;
    const auto k_Both =
        Cli::RewriteTrace(k_TwoFrames, k_TwoScan, "foo\nsrc/a.agni:4:1\n\nbar\nsrc/a.agni:10:1\n", resolved);
    Require(resolved, "complete pair not resolved");
    Require(k_Both == "panic\n  #0 foo at src/a.agni:4:1\n  #1 bar at src/a.agni:10:1\n", "complete rewrite mismatch");
}
} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    CheckIncompleteRecords();
    size_t files = 0;
    for (int i = 1; i < argc; ++i)
    {
        std::error_code ec;
        const std::filesystem::recursive_directory_iterator k_End;
        for (std::filesystem::recursive_directory_iterator it(argv[i], ec); !ec && it != k_End; it.increment(ec))
        {
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc))
            {
                continue;
            }
            const auto k_Text = Agni::TryReadWholeFile(it->path());
            if (!k_Text)
            {
                std::fprintf(stderr, "fuzz_symbolize: input %zu failed to read %s: %s\n", files + 1,
                             it->path().string().c_str(), k_Text.error().c_str());
                std::printf("fuzz_symbolize: %zu inputs\n", files);
                return 1;
            }
            std::vector<uint8_t> bytes(k_Text->size());
            if (!bytes.empty())
            {
                std::memcpy(bytes.data(), k_Text->data(), k_Text->size());
            }
            LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
            ++files;
        }
        if (ec)
        {
            std::fprintf(stderr, "fuzz_symbolize: input %zu escaped: %s\n", files + 1, ec.message().c_str());
            return 1;
        }
    }
    std::printf("fuzz_symbolize: %zu inputs\n", files);
    return files ? 0 : 1;
}
#endif
