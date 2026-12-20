#ifndef AGNI_SRC_PACKAGE_C_IMPORTS_H_
#define AGNI_SRC_PACKAGE_C_IMPORTS_H_

#include <expected>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "package/c_inputs.h"
#include "package/error.h"
#include "package/package_graph.h"

namespace crux::project {

// R6a.9e: where the build cache keeps the generated module of `import` of the
// package at `root`
// (`<root>/.agni/c-import/<first segment>/<rest>.agni`), and its bind-c
// `--module` text.
std::filesystem::path CImportOutput(const std::filesystem::path& root,
                                    const CImport& import);
std::string CImportModuleDeclaration(const CImport& import);
// `<root>/vendor/c-import/<segments>.agni`: where `agni bind-c --vendor`
// commits a table's output (D792). A module root whose `vendor/c-import/<root>`
// directory exists is read from there (no libclang, no generation), never from
// the cache.
std::filesystem::path CImportVendored(const std::filesystem::path& root,
                                      const CImport& import);
bool CImportIsVendored(const std::filesystem::path& root,
                       const CImport& import);
// Reads agni.lock's `[[c_import]]` rows (untrusted: count, keys, spellings
// bounded; PKG0007 names the row index, never echoes its bytes). No lock / no
// array -> empty.
[[nodiscard]] std::expected<std::vector<CImportLock>, Error> TryReadCImportLock(
    const std::filesystem::path& root);
std::vector<CImportLock> ReadCImportLock(const std::filesystem::path& root);
// Records `current` (this build's rows for `target`) in agni.lock. `locked`:
// nothing written; a missing, `stale` or different row -> PKG0007 drift naming
// the table. Else this target's rows are replaced, rows of tables no longer
// declared dropped, other targets' rows kept.
[[nodiscard]] std::expected<void, Error> TryRecordCImportLock(
    const std::filesystem::path& root, const Package& package,
    const std::string& target, const std::vector<CImportLock>& current,
    bool locked, const std::set<std::string>& extra_known_names = {});
void RecordCImportLock(const std::filesystem::path& root,
                       const Package& package, const std::string& target,
                       const std::vector<CImportLock>& current, bool locked,
                       const std::set<std::string>& extra_known_names = {});

// R6a.9e: adds one synthetic package per distinct first module segment of the
// entry package's c-imports (source root = its cache directory) and the alias
// to the entry package. A missing generated module -> PKG0002 "run agni build"
// (check / LSP never run libclang).
[[nodiscard]] std::expected<void, Error> TryAttachCImports(
    Graph& graph, const std::vector<CImport>& extra = {},
    const std::map<std::string, std::vector<CImport>>& per_pkg_extra = {});
void AttachCImports(
    Graph& graph, const std::vector<CImport>& extra = {},
    const std::map<std::string, std::vector<CImport>>& per_pkg_extra = {});

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_C_IMPORTS_H_
