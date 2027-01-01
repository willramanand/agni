#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

// Metadata snapshot of a manifest, lock, or entry-existence input captured
// before resolution reads it (CR-265).
struct ResolvedInputStamp
{
    std::filesystem::path m_Path;
    bool m_Exists = false;
    uintmax_t m_Size = 0;
    std::filesystem::file_time_type m_Time{};
    bool m_ExistenceOnly = false;
    auto operator==(const ResolvedInputStamp&) const -> bool = default;
};

// `offline` (RF2.c PK.1): a git dependency missing from the cache is an error,
// never fetched. When `outStamps` is non-null, it receives pre-read stamps of
// the manifests, lockfile, and default entry candidates consumed by resolution.
[[nodiscard]]
auto TryResolve(const std::filesystem::path& root, bool locked, bool prepare, bool offline = false,
                const std::filesystem::path& logicalRoot = {}, std::vector<ResolvedInputStamp>* outStamps = nullptr)
    -> std::expected<Graph, Error>;

[[nodiscard]]
auto TryCreateProject(const std::filesystem::path& destination, bool library) -> std::expected<void, Error>;

} // namespace Agni::Project
