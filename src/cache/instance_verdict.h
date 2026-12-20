#ifndef AGNI_SRC_CACHE_INSTANCE_VERDICT_H_
#define AGNI_SRC_CACHE_INSTANCE_VERDICT_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"

namespace crux {

struct Program;

// --- L4.3 Instance Verdict Cache ---

constexpr size_t instance_verdict_max_bytes = size_t{64} << 20;
constexpr size_t instance_verdict_entry_limit = size_t{1} << 20;
constexpr size_t instance_verdict_dep_limit = size_t{1} << 16;

size_t instance_verdict_size_bound(size_t entries);
bool instance_verdict_cache_enabled();
std::optional<std::filesystem::path> instance_verdict_cache_directory();

enum class VerdictInvalidationReason : uint8_t {
  None = 0,
  Template,
  Substitution,
  Layout,
  ImplIdentity,
  ConstArg,
  ReceiverResult,
  Dependency,
};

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

  Digest combined_key(const Digest& secret) const;
};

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

Digest compute_instance_verdict_slot_key(const Digest& secret,
                                         const Program& program,
                                         bool whole_program,
                                         bool cross_unit_inline,
                                         bool recheck_borrows);

std::optional<std::string> format_instance_verdict_cache(
    const Digest& secret, const InstanceVerdictCache& cache);
std::optional<InstanceVerdictCache> parse_instance_verdict_cache(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = instance_verdict_max_bytes);
std::optional<InstanceVerdictCache> read_instance_verdict_cache(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool write_instance_verdict_cache(const Digest& secret,
                                  const std::filesystem::path& dir,
                                  const InstanceVerdictCache& cache);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_INSTANCE_VERDICT_H_
