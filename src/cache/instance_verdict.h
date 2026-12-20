#ifndef AGNI_SRC_CACHE_INSTANCE_VERDICT_H_
#define AGNI_SRC_CACHE_INSTANCE_VERDICT_H_

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "partition/InstanceVerdict.hpp"

namespace Agni {

struct Program;

// --- L4.3 Instance Verdict Cache ---

constexpr size_t kInstanceVerdictMaxBytes = size_t{64} << 20;
constexpr size_t kInstanceVerdictEntryLimit = size_t{1} << 20;
constexpr size_t kInstanceVerdictDepLimit = size_t{1} << 16;

size_t InstanceVerdictSizeBound(size_t entries);
bool InstanceVerdictCacheEnabled();
std::optional<std::filesystem::path> InstanceVerdictCacheDirectory();

Digest ComputeInstanceVerdictSlotKey(const Digest& secret,
                                     const Program& program, bool whole_program,
                                     bool cross_unit_inline,
                                     bool recheck_borrows);

std::optional<std::string> FormatInstanceVerdictCache(
    const Digest& secret, const InstanceVerdictCache& cache);
std::optional<InstanceVerdictCache> ParseInstanceVerdictCache(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = kInstanceVerdictMaxBytes);
std::optional<InstanceVerdictCache> ReadInstanceVerdictCache(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool WriteInstanceVerdictCache(const Digest& secret,
                               const std::filesystem::path& dir,
                               const InstanceVerdictCache& cache);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_INSTANCE_VERDICT_H_
