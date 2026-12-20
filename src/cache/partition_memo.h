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

namespace crux {

struct Program;
struct ReachabilityOptions;
struct SummaryReachMap;
struct Type;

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

struct MemoFnRef {
  uint32_t unit = 0;
  std::string link_name;
  bool operator==(const MemoFnRef&) const = default;
};

struct MemoInstanceSpec {
  uint32_t unit = 0;
  bool is_async_poll = false;
  std::string template_link_name;
  std::string link_name;
  std::vector<std::string> encoded_args;
  std::vector<std::string> layout_types;
  bool operator==(const MemoInstanceSpec&) const = default;
};

struct MemoCguSpec {
  uint32_t unit = 0;
  uint32_t bucket = 0;
  uint32_t buckets = 1;
  bool entry = false;
  bool whole_program = false;
  bool statics = false;
  bool instances = false;
  bool std_instances = false;
  std::vector<MemoFnRef> non_generic_fns;
  std::vector<uint32_t> placed_instances;
  std::vector<uint32_t> providers;
  std::vector<MemoFnRef> generic_providers;
  std::vector<std::string> layout_types;
  bool operator==(const MemoCguSpec&) const = default;
};

struct PartitionMemo {
  Digest slot_key{};
  Digest program_digest{};
  bool instances_owned = false;
  bool cross_unit_inline = false;
  bool reachability_pruned = false;
  uint64_t instances_placed = 0;
  std::vector<Digest> unit_inputs;
  std::vector<Digest> unit_placements;
  std::vector<std::string> exported_fns;
  std::vector<MemoFnRef> reached_extern_functions;
  std::vector<MemoFnRef> reached_extern_globals;
  std::vector<MemoFnRef> const_for_fns;
  std::vector<MemoInstanceSpec> instances;
  std::vector<MemoCguSpec> cgus;
  bool operator==(const PartitionMemo&) const = default;
};

struct PartitionMemoKeyInfo {
  Digest slot_key{};
  Digest program_digest{};
  std::vector<Digest> unit_inputs;
  std::vector<Digest> unit_placements;
};

std::optional<Type> decode_memo_type(const Program& program,
                                     std::string_view encoded);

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
