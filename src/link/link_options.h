#ifndef AGNI_SRC_LINK_LINK_OPTIONS_H_
#define AGNI_SRC_LINK_LINK_OPTIONS_H_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni {

// H1.5 (D82): the link arguments `--sanitize=<set>` appends (`address`,
// `fuzzer`, `address,fuzzer`; empty: that set's runtime was not captured on
// this host).
[[nodiscard]] std::expected<std::vector<std::string>, std::string>
SanitizerLinkArguments(std::string_view set);
// R10.3 / Phase 4B: link tuning per optimization level. At -O0 (dev) and -O1
// (fast dev release), disables ICF (/OPT:NOICF on Windows, --icf=none on Linux)
// when the base link line enables it, keeping /OPT:REF / --gc-sections enabled;
// -O2/-O3 keep /OPT:REF,ICF / --icf=safe.
std::vector<std::string> ReleaseLinkArguments(int opt_level);
// Ensures dead-section garbage collection (/OPT:REF on Windows, --gc-sections
// on Linux) is enabled even when /DEBUG overrides defaults or the captured link
// line omitted it.
std::vector<std::string> DeadStripLinkArguments(std::string_view os,
                                                bool debug_enabled);
// Perf P1a: cap linker worker threads (/threads:N on lld-link, --threads=N on
// ld.lld) to the effective worker budget so the linker does not oversubscribe
// high-core machines.
std::vector<std::string> LinkerThreadArguments(std::string_view os,
                                               std::size_t threads);
// Perf Track 4: persistent ThinLTO cache arguments (`/lldltocache:<dir>` on
// Windows `lld-link`,
// `--thinlto-cache-dir=<dir>` on ELF `ld.lld`, `-cache_path_lto <dir>` on macOS
// `ld64.lld`). Returns empty when `!incremental`, `cache_dir` is empty,
// `AGNI_NO_INCREMENTAL` is set, or the configured
// linker is not lld.
std::vector<std::string> ThinLtoCacheArguments(
    std::string_view os, const std::filesystem::path& cache_dir,
    bool incremental = true);
// H1.5 (D510): the configured ASan runtime DLL (absolute; empty off Windows /
// without ASan).
std::filesystem::path AsanRuntimeDll();

}  // namespace Agni

#endif  // AGNI_SRC_LINK_LINK_OPTIONS_H_
