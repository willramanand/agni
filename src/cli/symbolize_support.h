#ifndef AGNI_SRC_CLI_SYMBOLIZE_SUPPORT_H_
#define AGNI_SRC_CLI_SYMBOLIZE_SUPPORT_H_

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::cli {
// H1.6 (D85): `log` with each `crux-frame` line of a panic trace rewritten
// through llvm-symbolizer against `executable`; unchanged (and `warning` set)
// when it cannot.
std::string SymbolizeLog(const std::filesystem::path& executable,
                         const std::string& log, std::string& warning);
// H1.6b bounds (D524): trace frames symbolized, frame / header line length,
// inlined entries per frame, symbolizer stdout, symbolizer wall time, `agni
// symbolize` log size, image read.
struct SymbolizeLimits {
  static constexpr size_t kFrames = 256, kLine = 4096, kInlined = 64,
                          kSymbolizerOutput = size_t{1} << 20,
                          kLog = size_t{64} << 20, kImage = size_t{1} << 30;
  static constexpr unsigned kTimeoutMs = 30000;
};
struct TraceFrame {
  size_t begin, end;  // the frame line's bytes in the log, line break included
  std::string_view ending;  // "\r\n", "\n" or "" (last line)
  unsigned index;           // the `crux-frame <n>` field: 0 starts a trace
  unsigned long long address;
};
struct TraceScan {
  std::vector<TraceFrame> frames;
  std::vector<std::string>
      build_ids;  // each `crux-trace build-id=` header (may be empty)
  bool over_frames = false;
};
// The pure (fuzzed) parts of SymbolizeLog: scan the log, rewrite its frame
// lines from the symbolizer's output (every other byte copied as is), read a PE
// / ELF image's build id.
TraceScan ScanTrace(std::string_view log);
std::string RewriteTrace(std::string_view log, const TraceScan& scan,
                         std::string_view symbolizer_output, bool& resolved);
std::string ExecutableBuildId(std::string_view image);
}  // namespace Agni::cli

#endif  // AGNI_SRC_CLI_SYMBOLIZE_SUPPORT_H_
