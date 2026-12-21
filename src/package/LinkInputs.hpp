#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "Target.hpp"

namespace Agni::Project
{

// CI.2 (project-link-inputs.md): a `libraries` name found in its package's
// `library-dirs`
// (`file` canonical, inside the package root, at most
// max_project_library_bytes; `digest` = BLAKE3 hex of its bytes). `system`: the
// other names (R6a.8 `--link-lib`). A name several packages use appears once
// and must resolve the same way in each (PKG0001 otherwise).
inline constexpr size_t k_MaxLibraryDirs = 16, k_MaxLibraryDirBytes = 256;
inline constexpr uintmax_t k_MaxProjectLibraryBytes = uintmax_t{1} << 30U;
inline constexpr size_t k_MaxLinkLibraryLockEntries = 256;
struct ProjectLibrary
{
    std::string m_Name;
    std::filesystem::path m_File;
    std::string m_Digest;
    // Windows: the library asks for the dynamic CRT (`/DEFAULTLIB:msvcrt`, built
    // /MD, or COFF undefined `__imp_` UCRT/vcruntime symbol references) while
    // programs link the static one: the build warns (D-CI2-5), the link would
    // hold both.
    bool m_DynamicCrt = false;
};
struct LinkInputs
{
    std::vector<std::string> m_System;
    std::vector<ProjectLibrary> m_Files;
};
// Untrusted manifests: each dir is canonicalized and must lie inside its
// package root, as must each resolved file (regular, size bounded); any
// violation -> PKG0001 naming package, target and index, never the value. Reads
// only the selected target's lists. `cache_root` (optional, a tool-managed
// directory): digests and CRT scans of unchanged libraries are cached there by
// file metadata, so a no-op build reads no library bytes.
[[nodiscard]]
auto TryResolveLinkInputs(const Graph& graph, const TargetDescription& target,
                          const std::filesystem::path& cacheRoot = {}) -> std::expected<LinkInputs, Error>;
// `[[link_library]]` rows `{ target, package, name, digest }` of the workspace
// lock, one per owning package (D-CI2-7). `locked`: nothing written; a missing
// row, another digest, or a row of this target a graph package names that no
// library-dirs file matches now -> PKG0007. Else the graph's packages' rows of
// this target are replaced, their other targets' rows kept while still named,
// and rows of packages outside the graph (other workspace members) untouched.
[[nodiscard]]
auto TryRecordLinkLibraryLock(const std::filesystem::path& root, const Graph& graph, const std::string& target,
                              const std::vector<ProjectLibrary>& current, bool locked) -> std::expected<void, Error>;

} // namespace Agni::Project
