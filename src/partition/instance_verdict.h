#ifndef AGNI_SRC_PARTITION_INSTANCE_VERDICT_H_
#define AGNI_SRC_PARTITION_INSTANCE_VERDICT_H_

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {

class Instantiator;
struct Partition;
struct Program;

struct InstanceVerdictEntry {
  std::string instance_id;
  Digest verdict_key{};
  Digest template_digest{};
  Digest substitution_digest{};
  Digest layout_digest{};
  Digest impl_digest{};
  Digest const_digest{};
  Digest receiver_result_digest{};
  bool passed = true;
  bool is_async = false;
  std::vector<Digest> dep_keys;
  bool operator==(const InstanceVerdictEntry&) const = default;
};

struct InstanceVerdictCache {
  Digest slot_key{};
  std::vector<InstanceVerdictEntry> entries;
  bool operator==(const InstanceVerdictCache&) const = default;
};

struct InstanceVerdictStats {
  uint64_t total_instances = 0;
  uint64_t new_count = 0;
  uint64_t reused_count = 0;
  uint64_t invalidated_count = 0;
  uint64_t inv_template = 0;
  uint64_t inv_substitution = 0;
  uint64_t inv_layout = 0;
  uint64_t inv_impl = 0;
  uint64_t inv_const = 0;
  uint64_t inv_receiver_result = 0;
  uint64_t inv_dependency = 0;
  bool cache_loaded = false;
  bool tamper_fallback = false;
  bool written = false;
};

// Recheck mask and report labels use the same order as Partition::instances.
// A missing next record means verdict reuse was bypassed.
struct InstanceVerdicts {
  explicit InstanceVerdicts(size_t count)
      : need_recheck(count, 1), labels(count, "new") {
    stats.total_instances = count;
  }

  std::vector<uint8_t> need_recheck;
  std::vector<std::string> labels;
  InstanceVerdictStats stats;
  std::optional<InstanceVerdictCache> next;
};

InstanceVerdicts EvaluateInstanceVerdicts(const Program& program,
                                          const Instantiator& inst,
                                          const Partition& result,
                                          const Digest& secret,
                                          const Digest& slot_key,
                                          const InstanceVerdictCache* previous);

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_INSTANCE_VERDICT_H_
