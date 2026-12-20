#ifndef AGNI_SRC_CACHE_SNAPSHOT_PROGRAM_TABLES_H_
#define AGNI_SRC_CACHE_SNAPSHOT_PROGRAM_TABLES_H_

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "base/string_hash.h"
#include "model/storage_layout.h"

namespace crux::snapshot_internal {

// ============================================================================
// Program-Level Blob Format (for merge & subset-filtered hydration)
// ============================================================================

struct RawProgramEntry {
  std::string key;
  std::vector<std::string> req_modules;
  std::string payload;  // opaque binary bytes (with its own string table if
                        // needed, or raw)
};

struct ProgramTablesBlob {
  bool has_const_for = false;
  uint64_t alias_result_positions = 0;
  uint64_t type_name_bytes_spent = 0;
  std::vector<RawProgramEntry> struct_instances;
  std::vector<RawProgramEntry> enum_instances;
  std::vector<RawProgramEntry> tuple_structures;
  std::vector<RawProgramEntry> closure_environments;
  std::vector<RawProgramEntry> result_shapes;
  std::map<std::string, StorageLayout> nominal_layouts;
  std::map<std::string, uint64_t> nominal_depths;
  std::vector<RawProgramEntry> conformances;
  std::vector<RawProgramEntry> associated_types;
  std::vector<RawProgramEntry> associated_consts;
  std::vector<RawProgramEntry> conformance_methods;
  std::vector<RawProgramEntry> conformance_homes;
  std::vector<RawProgramEntry> struct_interface_methods;
  std::vector<RawProgramEntry> const_for_reqs;
  std::vector<RawProgramEntry> generic_edges;
  std::vector<RawProgramEntry> static_assert_reqs;
};

std::string encode_program_tables(const ProgramTablesBlob& pt);
bool decode_program_tables(std::string_view bytes, ProgramTablesBlob& pt);
void merge_raw_entries(std::vector<RawProgramEntry>& dst,
                       const std::vector<RawProgramEntry>& extra,
                       const std::unordered_set<std::string>& valid_modules);
bool all_reqs_live(const std::vector<std::string>& reqs,
                   const StringUnorderedMap<size_t>& live_by_mod);

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_PROGRAM_TABLES_H_
