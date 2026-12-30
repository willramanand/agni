#pragma once

#include <filesystem>
#include <optional>
#include <vector>

#include "base/Digest.hpp"
#include "cache/Products.hpp"
#include "link/CoffInspection.hpp"
#include "link/DevDeps.hpp"
#include "link/DevPartition.hpp"

namespace Agni
{

// Phase 8B fast-path index for Windows `--dev-shared-deps`: a MAC-verified
// zero-false-negative Bloom filter snapshot stored in
// `<cache_root>/dev-deps/idx-<cand_key32>.idx`. On warm edits where the
// candidate stdlib+vendor set is unchanged, verifying only the tiny user EXE
// objects against the Bloom filters proves Rules 1-4 without reading
// any stdlib `.o` or vendor `.a`.
auto TryDevDepsFastHitWindows(const Digest& secret, const DevDepsKeyInput& allCandidatesKey,
                              const std::vector<CoffSymbolSummary>& exeObjects, const std::filesystem::path& cacheRoot,
                              StatIndex* statIndex) -> std::optional<DevDepsResult>;

void WriteDevDepsFastIndexWindows(const Digest& secret, const DevDepsKeyInput& allCandidatesKey,
                                  const std::vector<DevDepsCandidate>& candidates,
                                  const std::filesystem::path& cacheRoot);

} // namespace Agni
