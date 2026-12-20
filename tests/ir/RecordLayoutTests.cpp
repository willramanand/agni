#include "ir/RecordLayout.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/StorageLayout.hpp"
#include "target.hpp"

namespace {

void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::runtime_error(reason);
  }
}

Agni::BuiltinAnnotation Directive(const char* name, std::uint64_t number) {
  Agni::BuiltinAnnotation directive{};
  directive.m_Space = "layout";
  directive.m_Name = name;
  directive.m_Number = number;
  return directive;
}

void CheckAlignment() {
  const auto raised = Agni::Layout::Aligned({9, 1}, 8);
  Require(raised.m_Size == 16 && raised.m_Align == 8, "record alignment and size");
  const auto field = Agni::Layout::FieldAligned({9, 1}, 8);
  Require(field.m_Size == 9 && field.m_Align == 8,
          "field alignment preserves size");
  const auto kept = Agni::Layout::Aligned({16, 8}, 4);
  Require(kept.m_Size == 16 && kept.m_Align == 8, "alignment never decreases");
  constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
  Require(Agni::Layout::Aligned({kMax, 1}, 8).m_Size == kMax, "saturated size");
  const auto combined = Agni::Layout::UnionOf({{16, 8}, {17, 1}});
  Require(combined.m_Size == 24 && combined.m_Align == 8, "union tail padding");
}

void CheckTargets() {
  Agni::TargetDescription itanium{};
  itanium.abi = "itanium";
  Agni::TargetDescription msvc{};
  msvc.abi = "msvc";
  Agni::Structure record{};
  record.m_CLayout = true;
  record.m_Fields.resize(2);
  record.m_Fields[0].m_Annotations = {Directive("bits", 3)};
  record.m_Fields[1].m_Annotations = {Directive("bits", 5)};
  const std::vector<Agni::StorageLayout> storage = {{1, 1}, {4, 4}};
  const auto shared = Agni::Layout::CStructPlaces(record, storage, itanium);
  Require(shared.fields[1].byte_offset == 0 &&
              shared.fields[1].bit_offset == 3 &&
              shared.fields[1].bit_width == 5 && shared.whole.m_Size == 4 &&
              shared.whole.m_Align == 4,
          "Itanium shares bitfield units across declared types");
  const auto separate = Agni::Layout::CStructPlaces(record, storage, msvc);
  Require(separate.fields[1].byte_offset == 4 &&
              separate.fields[1].bit_offset == 0 && separate.whole.m_Size == 8 &&
              separate.whole.m_Align == 4,
          "MSVC opens a new bitfield unit when the declared size changes");

  record.m_Annotations = {Directive("packed", 2)};
  auto& field = record.m_Fields[1];
  field.m_Annotations = {Directive("align", 8)};
  Require(Agni::Layout::FieldAlignment(4, record, field, itanium) == 2,
          "Itanium pragma pack limits an explicit raise");
  Require(Agni::Layout::FieldAlignment(4, record, field, msvc) == 8,
          "MSVC preserves an explicit raise");
  record.m_Annotations.front().m_Number.reset();
  Require(Agni::Layout::FieldAlignment(4, record, field, itanium) == 8,
          "bare packed preserves an explicit raise");
}
}  // namespace

int main() {
  try {
    CheckAlignment();
    CheckTargets();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
