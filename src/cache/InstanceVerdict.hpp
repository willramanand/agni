#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "base/Digest.hpp"
#include "partition/InstanceVerdict.hpp"

namespace Agni
{

struct Program;

// --- L4.3 Instance Verdict Cache ---

constexpr size_t k_InstanceVerdictMaxBytes = size_t{64} << 20U;
constexpr size_t k_InstanceVerdictEntryLimit = size_t{1} << 20U;
constexpr size_t k_InstanceVerdictDepLimit = size_t{1} << 16U;

auto InstanceVerdictSizeBound(size_t entries) -> size_t;
auto InstanceVerdictCacheEnabled() -> bool;
auto InstanceVerdictCacheDirectory() -> std::optional<std::filesystem::path>;

auto ComputeInstanceVerdictSlotKey(const Digest& secret, const Program& program, bool wholeProgram,
                                   bool crossUnitInline, bool recheckBorrows) -> Digest;

auto FormatInstanceVerdictCache(const Digest& secret, const InstanceVerdictCache& cache) -> std::optional<std::string>;
auto ParseInstanceVerdictCache(const Digest& secret, std::string_view bytes,
                               size_t maxBytes = k_InstanceVerdictMaxBytes) -> std::optional<InstanceVerdictCache>;
auto ReadInstanceVerdictCache(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<InstanceVerdictCache>;
auto WriteInstanceVerdictCache(const Digest& secret, const std::filesystem::path& dir,
                               const InstanceVerdictCache& cache) -> bool;

} // namespace Agni
