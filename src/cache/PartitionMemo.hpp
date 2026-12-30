#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "partition/Memo.hpp"

namespace Agni
{

struct Program;
struct ReachabilityOptions;
struct SummaryReachMap;

// L4.2b (D3.3): Bounded, MAC-authenticated partition & instance placement
// memoization, keyed per build by target/opt/strategy configuration plus
// ordered per-unit placement digests (masked declaration/template/non-plain
// context + canonical unit effect multiset).
constexpr size_t k_PartitionMemoMaxBytes = size_t{64} << 20U;
constexpr size_t k_PartitionMemoUnitLimit = size_t{1} << 20U;
constexpr size_t k_PartitionMemoCguLimit = size_t{1} << 20U;
constexpr size_t k_PartitionMemoInstanceLimit = size_t{1} << 20U;
constexpr size_t k_PartitionMemoFnLimit = size_t{1} << 22U;

auto PartitionMemoSizeBound(size_t units) -> size_t;
auto PartitionMemoEnabled() -> bool;
auto PartitionMemoDirectory() -> std::optional<std::filesystem::path>;

struct PartitionMemoKeyInfo
{
    Digest m_SlotKey{};
    Digest m_ProgramDigest{};
    std::vector<Digest> m_UnitInputs;
    std::vector<Digest> m_UnitPlacements;
};

auto ComputePartitionSlotKey(const Digest& secret, const Program& program, int optLevel,
                             const ReachabilityOptions& reachOpts) -> Digest;

[[nodiscard]]
auto ComputePartitionMemoKey(const Digest& secret, const Program& program, int optLevel,
                             const ReachabilityOptions& reachOpts, const SummaryReachMap* summaryReach,
                             const PartitionMemo* candidate = nullptr) -> std::optional<PartitionMemoKeyInfo>;

auto FormatPartitionMemo(const Digest& secret, const PartitionMemo& memo) -> std::optional<std::string>;
auto ParsePartitionMemo(const Digest& secret, std::string_view bytes, size_t maxBytes = k_PartitionMemoMaxBytes)
    -> std::optional<PartitionMemo>;
auto ReadPartitionMemo(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<PartitionMemo>;
auto WritePartitionMemo(const Digest& secret, const std::filesystem::path& dir, const PartitionMemo& memo) -> bool;

} // namespace Agni
