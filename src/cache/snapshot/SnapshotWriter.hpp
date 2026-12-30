#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Program.hpp"

namespace Agni::SnapshotInternal
{

auto SerializeSnapshotImpl(const Digest& secret, const Digest& contextDigest, const Program& program,
                           const std::filesystem::path& rootDir, const PtrLookup& ptrs,
                           const std::vector<size_t>& ownedUnitIndices, const StdSnapshot* existingToMerge,
                           bool isPkgMode, std::string* failReasonOut = nullptr) -> std::optional<std::string>;

} // namespace Agni::SnapshotInternal
