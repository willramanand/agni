#ifndef AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/pointer_lookup.h"
#include "cache/snapshot/snapshot_store.h"
#include "model/Program.hpp"

namespace Agni::snapshot_internal {

std::optional<std::string> SerializeSnapshotImpl(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const std::filesystem::path& root_dir, const PtrLookup& ptrs,
    const std::vector<size_t>& owned_unit_indices,
    const StdSnapshot* existing_to_merge, bool is_pkg_mode);

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_H_
