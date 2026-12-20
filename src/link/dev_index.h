#ifndef AGNI_SRC_LINK_DEV_INDEX_H_
#define AGNI_SRC_LINK_DEV_INDEX_H_

#include <filesystem>
#include <optional>
#include <vector>

#include "base/Digest.hpp"
#include "cache/products.h"
#include "link/coff_inspection.h"
#include "link/dev_deps.h"
#include "link/dev_partition.h"

namespace Agni {

// Phase 8B fast-path index for Windows `--dev-shared-deps`: a MAC-verified
// zero-false-negative Bloom filter snapshot stored in
// `<cache_root>/dev-deps/idx-<cand_key32>.idx`. On warm edits where the
// candidate stdlib+vendor set is unchanged, verifying only the tiny user EXE
// objects against the Bloom filters proves Rules 1-4 without reading
// any stdlib `.o` or vendor `.a`.
std::optional<DevDepsResult> TryDevDepsFastHitWindows(
    const Digest& secret, const DevDepsKeyInput& all_candidates_key,
    const std::vector<CoffSymbolSummary>& exe_objects,
    const std::filesystem::path& cache_root, StatIndex* stat_index);

void WriteDevDepsFastIndexWindows(
    const Digest& secret, const DevDepsKeyInput& all_candidates_key,
    const std::vector<DevDepsCandidate>& candidates,
    const std::filesystem::path& cache_root);

}  // namespace Agni

#endif  // AGNI_SRC_LINK_DEV_INDEX_H_
