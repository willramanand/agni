#pragma once

#include <expected>
#include <filesystem>
#include <string>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

// `agni add ALIAS --path DIR` or `--git URL [--rev H | --tag T | --branch B |
// --version V]
// [--subdir D | --package P]`.
struct AddSource
{
    std::filesystem::path m_Path;
    std::string m_Git, m_Rev, m_Tag, m_Branch, m_Version, m_Subdir, m_Package;
    std::string m_Registry;
    bool m_IsRegistry = false;
};
// Writes the requirement into the manifest and re-resolves the lock (git:
// fetched unless `offline`). The same source again only re-resolves; `locked`
// refuses any change.
[[nodiscard]]
auto TryAddDependency(const std::filesystem::path& root, const std::string& alias, const AddSource& source, bool locked,
                      bool offline = false, const std::filesystem::path& logicalRoot = {})
    -> std::expected<void, Error>;
// `agni update [ALIAS]` (D-B19): resolves from the manifests alone (the old
// lock's selections are ignored) and rewrites agni.lock. A git package whose
// (url, rev) the old lock already pinned must still have that checksum (else
// PKG0007, nothing written). ALIAS (a dependency of the root package)
// re-fetches that git dependency first unless `offline`.
[[nodiscard]]
auto TryUpdate(const std::filesystem::path& root, const std::string& alias, bool offline,
               const std::filesystem::path& logicalRoot = {}) -> std::expected<Graph, Error>;

} // namespace Agni::Project
