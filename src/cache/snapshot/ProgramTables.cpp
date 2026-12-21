#include "cache/snapshot/ProgramTables.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "model/StorageLayout.hpp"

namespace Agni::snapshot_internal {

namespace {
void WriteRawEntries(BinWriter& w, const std::vector<RawProgramEntry>& v) {
  w.WriteVarUint(v.size());
  for (const auto& e : v) {
    w.WriteRawString(e.key);
    w.WriteVarUint(e.req_modules.size());
    for (const auto& m : e.req_modules) {
      w.WriteRawString(m);
    }
    w.WriteRawString(e.payload);
  }
}

bool ReadRawEntries(BinReader& r, std::vector<RawProgramEntry>& v) {
  const size_t n = r.Count(kMaxVecItems, 3);
  if (r.failed_) {
    return false;
  }
  v.resize(n);
  for (size_t i = 0; i < n; ++i) {
    v[i].key = r.ReadRawString();
    const size_t mn = r.Count(kStdSnapshotMaxUnits, 1);
    if (r.failed_) {
      return false;
    }
    v[i].req_modules.resize(mn);
    for (size_t j = 0; j < mn; ++j) {
      v[i].req_modules[j] = r.ReadRawString();
    }
    v[i].payload = r.ReadRawString();
    if (r.failed_) {
      return false;
    }
  }
  return true;
}

}  // namespace

std::string EncodeProgramTables(const ProgramTablesBlob& pt) {
  BinWriter w;
  w.WriteBool(pt.has_const_for);
  w.WriteVarUint(pt.alias_result_positions);
  w.WriteVarUint(pt.type_name_bytes_spent);
  WriteRawEntries(w, pt.struct_instances);
  WriteRawEntries(w, pt.enum_instances);
  WriteRawEntries(w, pt.tuple_structures);
  WriteRawEntries(w, pt.closure_environments);
  WriteRawEntries(w, pt.result_shapes);
  w.WriteVarUint(pt.nominal_layouts.size());
  for (const auto& [k, lay] : pt.nominal_layouts) {
    w.WriteRawString(k);
    w.WriteVarUint(lay.m_Size);
    w.WriteVarUint(lay.m_Align);
  }
  w.WriteVarUint(pt.nominal_depths.size());
  for (const auto& [k, d] : pt.nominal_depths) {
    w.WriteRawString(k);
    w.WriteVarUint(d);
  }
  WriteRawEntries(w, pt.conformances);
  WriteRawEntries(w, pt.associated_types);
  WriteRawEntries(w, pt.associated_consts);
  WriteRawEntries(w, pt.conformance_methods);
  WriteRawEntries(w, pt.conformance_homes);
  WriteRawEntries(w, pt.struct_interface_methods);
  WriteRawEntries(w, pt.const_for_reqs);
  WriteRawEntries(w, pt.generic_edges);
  WriteRawEntries(w, pt.static_assert_reqs);
  return std::move(w.buf_);
}

bool DecodeProgramTables(std::string_view bytes, ProgramTablesBlob& pt) {
  BinReader r(bytes.data(), bytes.size());
  pt.has_const_for = r.ReadBool();
  pt.alias_result_positions = r.ReadVarUint();
  pt.type_name_bytes_spent = r.ReadVarUint();
  if (!ReadRawEntries(r, pt.struct_instances) ||
      !ReadRawEntries(r, pt.enum_instances) ||
      !ReadRawEntries(r, pt.tuple_structures) ||
      !ReadRawEntries(r, pt.closure_environments) ||
      !ReadRawEntries(r, pt.result_shapes)) {
    return false;
  }
  {
    const size_t n = r.Count(kMaxVecItems, 3);
    if (r.failed_) {
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      std::string k = r.ReadRawString();
      StorageLayout lay;
      lay.m_Size = r.ReadVarUint();
      lay.m_Align = r.ReadVarUint();
      if (r.failed_) {
        return false;
      }
      pt.nominal_layouts.emplace(std::move(k), lay);
    }
  }
  {
    const size_t n = r.Count(kMaxVecItems, 2);
    if (r.failed_) {
      return false;
    }
    for (size_t i = 0; i < n; ++i) {
      std::string k = r.ReadRawString();
      const uint64_t d = r.ReadVarUint();
      if (r.failed_) {
        return false;
      }
      pt.nominal_depths.emplace(std::move(k), d);
    }
  }
  if (!ReadRawEntries(r, pt.conformances) ||
      !ReadRawEntries(r, pt.associated_types) ||
      !ReadRawEntries(r, pt.associated_consts) ||
      !ReadRawEntries(r, pt.conformance_methods) ||
      !ReadRawEntries(r, pt.conformance_homes) ||
      !ReadRawEntries(r, pt.struct_interface_methods) ||
      !ReadRawEntries(r, pt.const_for_reqs) ||
      !ReadRawEntries(r, pt.generic_edges) ||
      !ReadRawEntries(r, pt.static_assert_reqs)) {
    return false;
  }
  return !r.failed_ && r.Remaining() == 0;
}

void MergeRawEntries(std::vector<RawProgramEntry>& dst,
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

bool AllReqsLive(const std::vector<std::string>& reqs,
                 const StringUnorderedMap<size_t>& live_by_mod) {
  for (const auto& m : reqs) {
    if (!live_by_mod.contains(m)) {
      return false;
    }
  }
  return true;
}

}  // namespace Agni::snapshot_internal
