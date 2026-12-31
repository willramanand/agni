#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{

// H1.5 (D82): the link arguments `--sanitize=<set>` appends (`address`,
// `fuzzer`, `address,fuzzer`; empty: that set's runtime was not captured on
// this host).
[[nodiscard]]
auto SanitizerLinkArguments(std::string_view set) -> std::expected<std::vector<std::string>, std::string>;
// P09: link arguments for `--pgo-generate` (compiler-rt profile runtime
// archive; appends `--icf=none` on Linux when the base link line enables
// `--icf=safe`).
[[nodiscard]]
auto ProfileRuntimeLinkArguments(std::string_view os) -> std::expected<std::vector<std::string>, std::string>;
// R10.3 / Phase 4B: link tuning per optimization level. At -O0 (dev) and -O1
// (fast dev release), disables ICF (/OPT:NOICF on Windows, --icf=none on Linux)
// when the base link line enables it, keeping /OPT:REF / --gc-sections enabled;
// -O2/-O3 keep /OPT:REF,ICF / --icf=safe.
auto ReleaseLinkArguments(int optLevel) -> std::vector<std::string>;
auto ReleaseLinkArguments(std::string_view os, int optLevel) -> std::vector<std::string>;
// Ensures dead-section garbage collection (/OPT:REF on Windows, --gc-sections
// on Linux) is enabled even when /DEBUG overrides defaults or the captured link
// line omitted it.
auto DeadStripLinkArguments(std::string_view os, bool debugEnabled) -> std::vector<std::string>;
// Perf P1a: cap linker worker threads (/threads:N on lld-link, --threads=N on
// ld.lld) to the effective worker budget so the linker does not oversubscribe
// high-core machines.
auto LinkerThreadArguments(std::string_view os, std::size_t threads) -> std::vector<std::string>;
// Perf Track 4: persistent ThinLTO cache arguments (`/lldltocache:<dir>` on
// Windows `lld-link`,
// `--thinlto-cache-dir=<dir>` on ELF `ld.lld`, `-cache_path_lto <dir>` on macOS
// `ld64.lld`). Returns empty when `!incremental`, `cache_dir` is empty,
// `AGNI_NO_INCREMENTAL` is set, or the configured
// linker is not lld.
auto ThinLtoCacheArguments(std::string_view os, const std::filesystem::path& cacheDir, bool incremental = true)
    -> std::vector<std::string>;
// H1.5 (D510): the configured ASan runtime DLL (absolute; empty off Windows /
// without ASan).
auto AsanRuntimeDll() -> std::filesystem::path;

} // namespace Agni
