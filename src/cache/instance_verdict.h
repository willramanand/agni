#ifndef AGNI_SRC_CACHE_INSTANCE_VERDICT_H_
#define AGNI_SRC_CACHE_INSTANCE_VERDICT_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/digest.h"
#include "partition/instance_verdict.h"

namespace crux {

struct Program;

// --- L4.3 Instance Verdict Cache ---

constexpr size_t instance_verdict_max_bytes = size_t{64} << 20;
constexpr size_t instance_verdict_entry_limit = size_t{1} << 20;
constexpr size_t instance_verdict_dep_limit = size_t{1} << 16;

size_t instance_verdict_size_bound(size_t entries);
bool instance_verdict_cache_enabled();
std::optional<std::filesystem::path> instance_verdict_cache_directory();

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
