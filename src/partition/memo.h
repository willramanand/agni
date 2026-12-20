#ifndef AGNI_SRC_PARTITION_MEMO_H_
#define AGNI_SRC_PARTITION_MEMO_H_

#include <cstdint>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {

// A replayable placement describes functions and types by stable identity.
// It owns all names and indices independently of the live program and arena.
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

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_MEMO_H_
