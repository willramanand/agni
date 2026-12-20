#ifndef AGNI_SRC_DRIVER_CGU_ARTIFACTS_H_
#define AGNI_SRC_DRIVER_CGU_ARTIFACTS_H_
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {
// All columns use partition indices. Reuse validation fills hits. The joined
// workers supply the remaining digests, sizes and paths in scheduled order.
// Paths start in the shared store or staging and can change on publication.
struct CguArtifacts {
  CguArtifacts(std::size_t count, bool cross_unit_inline)
      : digests(count),
        sizes(count),
        objects(count),
        reused(count),
        std_reused(count),
        callees(cross_unit_inline ? count : 0) {}

  std::vector<Digest> keys;
  std::vector<Digest> digests;
  std::vector<std::uint64_t> sizes;
  std::vector<std::filesystem::path> objects;
  std::vector<bool> reused;
  std::vector<bool> std_reused;
  std::vector<std::size_t> misses;

  // Copy tracking exists only for per-module cross-unit inlining. An empty
  // callee list is distinct from an absent prediction.
  std::vector<Digest> base_keys;
  std::vector<std::optional<std::vector<std::string>>> callees;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_CGU_ARTIFACTS_H_
