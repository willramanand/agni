#ifndef AGNI_SRC_CACHE_PARTITION_MEMO_H_
#define AGNI_SRC_CACHE_PARTITION_MEMO_H_

#include <cstddef>
#include <cstdint>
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
constexpr size_t partition_memo_max_bytes = size_t{64} << 20;
constexpr size_t partition_memo_unit_limit = size_t{1} << 20;
constexpr size_t partition_memo_cgu_limit = size_t{1} << 20;
constexpr size_t partition_memo_instance_limit = size_t{1} << 20;
constexpr size_t partition_memo_fn_limit = size_t{1} << 22;

size_t partition_memo_size_bound(size_t units);
bool partition_memo_enabled();
std::optional<std::filesystem::path> partition_memo_directory();

struct PartitionMemoKeyInfo {
  Digest slot_key{};
  Digest program_digest{};
  std::vector<Digest> unit_inputs;
  std::vector<Digest> unit_placements;
};

Digest compute_partition_slot_key(const Digest& secret, const Program& program,
                                  int opt_level,
                                  const ReachabilityOptions& reach_opts);

PartitionMemoKeyInfo compute_partition_memo_key(
    const Digest& secret, const Program& program, int opt_level,
    const ReachabilityOptions& reach_opts, const SummaryReachMap* summary_reach,
    const PartitionMemo* candidate = nullptr);

std::optional<std::string> format_partition_memo(const Digest& secret,
                                                 const PartitionMemo& memo);
std::optional<PartitionMemo> parse_partition_memo(
    const Digest& secret, std::string_view bytes,
    size_t max_bytes = partition_memo_max_bytes);
std::optional<PartitionMemo> read_partition_memo(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);
bool write_partition_memo(const Digest& secret,
                          const std::filesystem::path& dir,
                          const PartitionMemo& memo);

}  // namespace crux

#endif  // AGNI_SRC_CACHE_PARTITION_MEMO_H_
