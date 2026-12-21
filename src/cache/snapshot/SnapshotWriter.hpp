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

namespace Agni::snapshot_internal {

std::optional<std::string> SerializeSnapshotImpl(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const std::filesystem::path& root_dir, const PtrLookup& ptrs,
    const std::vector<size_t>& owned_unit_indices,
    const StdSnapshot* existing_to_merge, bool is_pkg_mode);

}  // namespace Agni::snapshot_internal
