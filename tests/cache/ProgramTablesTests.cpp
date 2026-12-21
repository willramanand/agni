#include "cache/snapshot/ProgramTables.hpp"

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

namespace {
bool Require(bool ok, const char* message) {
  if (!ok) {
    std::fprintf(stderr, "%s\n", message);
    return false;
  }
  return true;
}

bool CheckWireBytes() {
  using Agni::snapshot_internal::DecodeProgramTables;
  using Agni::snapshot_internal::EncodeProgramTables;
  using Agni::snapshot_internal::ProgramTablesBlob;

  // Nonempty first and last categories expose changes in order or framing.
  constexpr char kBytes[] =
      "\x01\x80\x01\x07"  // const-for, alias positions, type-name bytes
      "\x01\x01"
      "S"
      "\x01\x01"
      "m"
      "\x02\x00\xff"      // struct with one dependency
      "\x00\x00\x00\x00"  // enums, tuples, closures, results
      "\x01\x01"
      "S"
      "\x08\x04"  // layout
      "\x01\x01"
      "S"
      "\x02"  // depth
      "\x00\x00\x00\x00\x00\x00\x00\x00"
      "\x01\x01"
      "a"
      "\x00\x01"
      "b";  // static assert
  const std::string_view wire(kBytes, sizeof(kBytes) - 1);
  ProgramTablesBlob tables;
  tables.has_const_for = true;
  tables.alias_result_positions = 128;
  tables.type_name_bytes_spent = 7;
  tables.struct_instances.push_back({"S", {"m"}, std::string("\x00\xff", 2)});
  auto& layout = tables.nominal_layouts["S"];
  layout.m_Size = 8;
  layout.m_Align = 4;
  tables.nominal_depths["S"] = 2;
  tables.static_assert_reqs.push_back({"a", {}, "b"});
  if (!Require(EncodeProgramTables(tables) == wire,
               "program tables field order")) {
    return false;
  }
  ProgramTablesBlob decoded;
  if (!Require(DecodeProgramTables(wire, decoded), "read existing bytes")) {
    return false;
  }
  const auto layout_it = decoded.nominal_layouts.find("S");
  if (!Require(decoded.alias_result_positions == 128 &&
                   decoded.struct_instances.size() == 1 &&
                   decoded.struct_instances[0].payload ==
                       tables.struct_instances[0].payload &&
                   layout_it != decoded.nominal_layouts.end() &&
                   layout_it->second.m_Align == 4 &&
                   decoded.static_assert_reqs.size() == 1 &&
                   EncodeProgramTables(decoded) == wire,
               "re-encode existing bytes")) {
    return false;
  }

  for (size_t end = 0; end < wire.size(); ++end) {
    ProgramTablesBlob truncated;
    if (!Require(!DecodeProgramTables(wire.substr(0, end), truncated),
                 "truncated tables")) {
      return false;
    }
  }
  ProgramTablesBlob extra;
  if (!Require(!DecodeProgramTables(std::string(wire) + "!", extra),
               "unexpected trailing data")) {
    return false;
  }
  auto invalid = std::string(wire);
  invalid.front() = 2;
  ProgramTablesBlob bad_flag;
  return Require(!DecodeProgramTables(invalid, bad_flag), "invalid boolean");
}
}  // namespace

int main() { return CheckWireBytes() ? 0 : 1; }
