#ifndef AGNI_SRC_CACHE_PARTITION_MEMO_H_
#define AGNI_SRC_CACHE_PARTITION_MEMO_H_

#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/digest.h"
#include "partition/memo.h"

namespace crux {

struct Program;
struct ReachabilityOptions;
struct SummaryReachMap;

// L4.2b (D3.3): Bounded, MAC-authenticated partition & instance placement
// memoization, keyed per build by target/opt/strategy configuration plus
// ordered per-unit placement digests (masked declaration/template/non-plain
// context + canonical unit effect multiset).
constexpr size_t kPartitionMemoMaxBytes = size_t{64} << 20;
constexpr size_t kPartitionMemoUnitLimit = size_t{1} << 20;
constexpr size_t kPartitionMemoCguLimit = size_t{1} << 20;
constexpr size_t kPartitionMemoInstanceLimit = size_t{1} << 20;
constexpr size_t kPartitionMemoFnLimit = size_t{1} << 22;

size_t PartitionMemoSizeBound(size_t units);
bool PartitionMemoEnabled();
std::optional<std::filesystem::path> PartitionMemoDirectory();

struct PartitionMemoKeyInfo {
  Digest slot_key{};
  Digest program_digest{};
  std::vector<Digest> unit_inputs;
  std::vector<Digest> unit_placements;
};

Digest ComputePartitionSlotKey(const Digest& secret, const Program& program,
                               int opt_level,
                               const ReachabilityOptions& reach_opts);

[[nodiscard]] std::expected<PartitionMemoKeyInfo, std::exception_ptr>
ComputePartitionMemoKey(const Digest& secret, const Program& program,
                        int opt_level, const ReachabilityOptions& reach_opts,
                        const SummaryReachMap* summary_reach,
                        const PartitionMemo* candidate = nullptr);

std::optional<std::string> FormatPartitionMemo(const Digest& secret,
                                               const PartitionMemo& memo);
std::optional<PartitionMemo> ParsePartitionMemo(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = kPartitionMemoMaxBytes);
std::optional<PartitionMemo> ReadPartitionMemo(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool WritePartitionMemo(const Digest& secret, const std::filesystem::path& dir,
                        const PartitionMemo& memo);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_PARTITION_MEMO_H_
