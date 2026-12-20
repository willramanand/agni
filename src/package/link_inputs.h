#ifndef AGNI_SRC_PACKAGE_LINK_INPUTS_H_
#define AGNI_SRC_PACKAGE_LINK_INPUTS_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/error.h"
#include "package/package_graph.h"
#include "target.hpp"

namespace crux::project {

// CI.2 (project-link-inputs.md): a `libraries` name found in its package's
// `library-dirs`
// (`file` canonical, inside the package root, at most
// max_project_library_bytes; `digest` = BLAKE3 hex of its bytes). `system`: the
// other names (R6a.8 `--link-lib`). A name several packages use appears once
// and must resolve the same way in each (PKG0001 otherwise).
inline constexpr size_t kMaxLibraryDirs = 16, kMaxLibraryDirBytes = 256;
inline constexpr uintmax_t kMaxProjectLibraryBytes = uintmax_t{1} << 30;
inline constexpr size_t kMaxLinkLibraryLockEntries = 256;
struct ProjectLibrary {
  std::string name;
  std::filesystem::path file;
  std::string digest;
  // Windows: the library asks for the dynamic CRT (`/DEFAULTLIB:msvcrt`, built
  // /MD, or COFF undefined `__imp_` UCRT/vcruntime symbol references) while
  // programs link the static one: the build warns (D-CI2-5), the link would
  // hold both.
  bool dynamic_crt = false;
};
struct LinkInputs {
  std::vector<std::string> system;
  std::vector<ProjectLibrary> files;
};
// Untrusted manifests: each dir is canonicalized and must lie inside its
// package root, as must each resolved file (regular, size bounded); any
// violation -> PKG0001 naming package, target and index, never the value. Reads
// only the selected target's lists. `cache_root` (optional, a tool-managed
// directory): digests and CRT scans of unchanged libraries are cached there by
// file metadata, so a no-op build reads no library bytes.
[[nodiscard]] std::expected<LinkInputs, Error> TryResolveLinkInputs(
    const Graph& graph, const TargetDescription& target,
    const std::filesystem::path& cache_root = {});
LinkInputs ResolveLinkInputs(const Graph& graph,
                             const TargetDescription& target,
                             const std::filesystem::path& cache_root = {});
// `[[link_library]]` rows `{ target, package, name, digest }` of the workspace
// lock, one per owning package (D-CI2-7). `locked`: nothing written; a missing
// row, another digest, or a row of this target a graph package names that no
// library-dirs file matches now -> PKG0007. Else the graph's packages' rows of
// this target are replaced, their other targets' rows kept while still named,
// and rows of packages outside the graph (other workspace members) untouched.
[[nodiscard]] std::expected<void, Error> TryRecordLinkLibraryLock(
    const std::filesystem::path& root, const Graph& graph,
    const std::string& target, const std::vector<ProjectLibrary>& current,
    bool locked);
void RecordLinkLibraryLock(const std::filesystem::path& root,
                           const Graph& graph, const std::string& target,
                           const std::vector<ProjectLibrary>& current,
                           bool locked);

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_LINK_INPUTS_H_
