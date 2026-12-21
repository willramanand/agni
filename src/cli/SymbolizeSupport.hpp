#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::Cli
{
// H1.6 (D85): `log` with each `agni-frame` line of a panic trace rewritten
// through llvm-symbolizer against `executable`; unchanged (and `warning` set)
// when it cannot.
auto SymbolizeLog(const std::filesystem::path& executable, const std::string& log, std::string& warning) -> std::string;
// H1.6b bounds (D524): trace frames symbolized, frame / header line length,
// inlined entries per frame, symbolizer stdout, symbolizer wall time, `agni
// symbolize` log size, image read.
struct SymbolizeLimits
{
    static constexpr size_t k_Frames = 256;
    static constexpr size_t k_Line = 4096;
    static constexpr size_t k_Inlined = 64;
    static constexpr size_t k_SymbolizerOutput = size_t{1} << 20U;
    static constexpr size_t k_Log = size_t{64} << 20U;
    static constexpr size_t k_Image = size_t{1} << 30U;
    static constexpr unsigned k_TimeoutMs = 30000;
};
struct TraceFrame
{
    size_t m_Begin, m_End;     // the frame line's bytes in the log, line break included
    std::string_view m_Ending; // "\r\n", "\n" or "" (last line)
    unsigned m_Index;          // the `agni-frame <n>` field: 0 starts a trace
    unsigned long long m_Address;
};
struct TraceScan
{
    std::vector<TraceFrame> m_Frames;
    std::vector<std::string> m_BuildIds; // each `agni-trace build-id=` header (may be empty)
    bool m_OverFrames = false;
};
// The pure (fuzzed) parts of SymbolizeLog: scan the log, rewrite its frame
// lines from the symbolizer's output (every other byte copied as is), read a PE
// / ELF image's build id.
auto ScanTrace(std::string_view log) -> TraceScan;
auto RewriteTrace(std::string_view log, const TraceScan& scan, std::string_view symbolizerOutput, bool& resolved)
    -> std::string;
auto ExecutableBuildId(std::string_view image) -> std::string;
} // namespace Agni::Cli
