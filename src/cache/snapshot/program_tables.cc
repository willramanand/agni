#include "cache/snapshot/program_tables.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/string_hash.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "model/storage_layout.h"

namespace crux::snapshot_internal {

namespace {
void write_raw_entries(BinWriter& w, const std::vector<RawProgramEntry>& v) {
  w.varu(v.size());
  for (const auto& e : v) {
    w.raw_str(e.key);
    w.varu(e.req_modules.size());
    for (const auto& m : e.req_modules) {
      w.raw_str(m);
    }
    w.raw_str(e.payload);
  }
}

bool read_raw_entries(BinReader& r, std::vector<RawProgramEntry>& v) {
  const size_t n = r.count(max_vec_items, 3);
  if (r.failed) {
    return false;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    v[i].key = r.raw_str();
    const size_t mn = r.count(std_snapshot_max_units, 1);
    if (r.failed) {
      return false;
    }
    v[i].req_modules.resize(mn);
    for (size_t j = 0; j < mn; ++j) {
      v[i].req_modules[j] = r.raw_str();
    }
    v[i].payload = r.raw_str();
    if (r.failed) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::string encode_program_tables(const ProgramTablesBlob& pt) {
  BinWriter w;
  w.b(pt.has_const_for);
  w.varu(pt.alias_result_positions);
  w.varu(pt.type_name_bytes_spent);
  write_raw_entries(w, pt.struct_instances);
  write_raw_entries(w, pt.enum_instances);
  write_raw_entries(w, pt.tuple_structures);
  write_raw_entries(w, pt.closure_environments);
  write_raw_entries(w, pt.result_shapes);
  w.varu(pt.nominal_layouts.size());
  for (const auto& [k, lay] : pt.nominal_layouts) {
    w.raw_str(k);
    w.varu(lay.size);
    w.varu(lay.align);
  }
  w.varu(pt.nominal_depths.size());
  for (const auto& [k, d] : pt.nominal_depths) {
    w.raw_str(k);
    w.varu(d);
  }
  write_raw_entries(w, pt.conformances);
  write_raw_entries(w, pt.associated_types);
  write_raw_entries(w, pt.associated_consts);
  write_raw_entries(w, pt.conformance_methods);
  write_raw_entries(w, pt.conformance_homes);
  write_raw_entries(w, pt.struct_interface_methods);
  write_raw_entries(w, pt.const_for_reqs);
  write_raw_entries(w, pt.generic_edges);
  write_raw_entries(w, pt.static_assert_reqs);
  return std::move(w.buf);
}

bool decode_program_tables(std::string_view bytes, ProgramTablesBlob& pt) {
  BinReader r(bytes.data(), bytes.size());
  pt.has_const_for = r.b();
  pt.alias_result_positions = r.varu();
  pt.type_name_bytes_spent = r.varu();
  if (!read_raw_entries(r, pt.struct_instances) ||
      !read_raw_entries(r, pt.enum_instances) ||
      !read_raw_entries(r, pt.tuple_structures) ||
      !read_raw_entries(r, pt.closure_environments) ||
      !read_raw_entries(r, pt.result_shapes)) {
    return false;
  }
  {
    const size_t n = r.count(max_vec_items, 3);
    if (r.failed) {
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      std::string k = r.raw_str();
      StorageLayout lay;
      lay.size = r.varu();
      lay.align = r.varu();
      if (r.failed) {
        return false;
      }
      pt.nominal_layouts.emplace(std::move(k), lay);
    }
  }
  {
    const size_t n = r.count(max_vec_items, 2);
    if (r.failed) {
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      std::string k = r.raw_str();
      const uint64_t d = r.varu();
      if (r.failed) {
        return false;
      }
      pt.nominal_depths.emplace(std::move(k), d);
    }
  }
  if (!read_raw_entries(r, pt.conformances) ||
      !read_raw_entries(r, pt.associated_types) ||
      !read_raw_entries(r, pt.associated_consts) ||
      !read_raw_entries(r, pt.conformance_methods) ||
      !read_raw_entries(r, pt.conformance_homes) ||
      !read_raw_entries(r, pt.struct_interface_methods) ||
      !read_raw_entries(r, pt.const_for_reqs) ||
      !read_raw_entries(r, pt.generic_edges) ||
      !read_raw_entries(r, pt.static_assert_reqs)) {
    return false;
  }
  return !r.failed && r.remaining() == 0;
}

void merge_raw_entries(std::vector<RawProgramEntry>& dst,
                       const std::vector<RawProgramEntry>& extra,
                       const std::unordered_set<std::string>& valid_modules) {
  std::unordered_set<std::string> seen;
  seen.reserve(dst.size() + extra.size());
  for (const auto& e : dst) {
    seen.insert(e.key);
  }
  for (const auto& e : extra) {
    if (seen.contains(e.key)) {
      continue;
    }
    bool all_valid = true;
    for (const auto& m : e.req_modules) {
      if (!valid_modules.contains(m)) {
        all_valid = false;
        break;
      }
    }
    if (all_valid) {
      seen.insert(e.key);
      dst.push_back(e);
    }
  }
  std::sort(dst.begin(), dst.end(),
            [](const RawProgramEntry& a, const RawProgramEntry& b) {
              return a.key < b.key;
            });
}

bool all_reqs_live(const std::vector<std::string>& reqs,
                   const StringUnorderedMap<size_t>& live_by_mod) {
  for (const auto& m : reqs) {
    if (!live_by_mod.contains(m)) {
      return false;
    }
  }
  return true;
}

}  // namespace crux::snapshot_internal
