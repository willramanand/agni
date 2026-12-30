#pragma once

#include "GitSource.hpp"
#include "package/CInputs.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include <expected>
#include <filesystem>
#include <string_view>
#include "Target.hpp"

#include <string>
#include <vector>

namespace Agni::Project
{

// VG G3a/G3b (PK.2 / PK.2b): host C / C++ `[c-source.<name>]` compilation, bounded depfile
// parsing, object cache (`agni-cobj-1`), static archiving, dedup/clash detection, and `[c-import]`
// binding bridge.
inline constexpr size_t k_MaxCSourceDepfileBytes = size_t{1024} * 1024;
inline constexpr size_t k_MaxCSourceDepfileDeps = 4096;
inline constexpr unsigned k_CSourceCompileTimeoutMs = 120000;

struct CSourceBuildResult
{
    std::vector<std::filesystem::path> m_Archives;
    std::vector<std::string> m_LinkLibraries;
    std::vector<CImport> m_SyntheticCImports;
    std::vector<CSourceLock> m_LockRows;
    std::vector<std::string> m_InputDigests; // "<archive>:<sha/blake3>" + source/dep inputs
    bool m_UsedCpp = false;
};

// Validates and parses a Makefile `.d` depfile under untrusted-input bounds: rejects oversized or
// cyclic/escaping paths (any `..`, any path outside `source_base` and allowed system include
// roots). Exposed cleanly so tests can exercise hostile depfiles directly too.
[[nodiscard]]
auto ParseCSourceDepfile(std::string_view content, const std::filesystem::path& sourceBase,
                         const std::vector<std::filesystem::path>& systemRoots)
    -> std::expected<std::vector<std::filesystem::path>, Error>;

// Fetches git `[c-source]` entries (when `fetch != GitFetch::unprepared`), verifies / compiles /
// caches objects into `<cache_dir>/c-source/<name>` (or `<root>/.agni/c-source/<name>` when
// `cache_dir` is null/empty) when `compile == true`, checks cross-graph dedup/clash rules, prepares
// synthetic `[c-import]` specs for any entry declaring `headers`, and collects target-specific
// `links` + static archives.
[[nodiscard]]
auto PrepareCSources(const Graph& graph, const FeatureSets& featureSets, const TargetDescription& target,
                     const std::string& profile, int optLevel, const std::string& debugLevel, GitFetch fetch,
                     bool compile, const std::filesystem::path* cacheDir = nullptr,
                     const std::filesystem::path* sysroot = nullptr) -> std::expected<CSourceBuildResult, Error>;

} // namespace Agni::Project
