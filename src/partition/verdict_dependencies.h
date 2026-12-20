#ifndef AGNI_SRC_PARTITION_VERDICT_DEPENDENCIES_H_
#define AGNI_SRC_PARTITION_VERDICT_DEPENDENCIES_H_

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {

struct InstanceVerdictKeyInputs {
  std::string instance_id;
  Digest slot_digest{};
  Digest template_digest{};
  Digest substitution_digest{};
  Digest layout_digest{};
  Digest impl_digest{};
  Digest const_digest{};
  Digest receiver_result_digest{};
  std::vector<Digest> dep_keys;

  Digest CombinedKey(const Digest& secret) const;
};

// Propagate callee identities in dependency order. Each recursive component
// shares one identity. Its callers inherit changes to any of its members.
// The canonicalized dependencies in inputs are also written to the record.
std::vector<Digest> ComputeVerdictKeys(
    const Digest& secret, std::span<InstanceVerdictKeyInputs> inputs,
    std::span<const std::vector<size_t>> callees);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_VERDICT_DEPENDENCIES_H_
