#include "ir/record_layout.h"

#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

#include "model/annotation.h"
#include "model/declarations.h"
#include "model/storage_layout.h"
#include "target.hpp"

namespace {

void Require(bool condition, const char* reason) {
  if (!condition) {
    throw std::runtime_error(reason);
  }
}

crux::BuiltinAnnotation Directive(const char* name, std::uint64_t number) {
  crux::BuiltinAnnotation directive{};
  directive.space = "layout";
  directive.name = name;
  directive.number = number;
  return directive;
}

void CheckAlignment() {
  const auto raised = crux::layout::Aligned({9, 1}, 8);
  Require(raised.size == 16 && raised.align == 8, "record alignment and size");
  const auto field = crux::layout::FieldAligned({9, 1}, 8);
  Require(field.size == 9 && field.align == 8,
          "field alignment preserves size");
  const auto kept = crux::layout::Aligned({16, 8}, 4);
  Require(kept.size == 16 && kept.align == 8, "alignment never decreases");
  constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();
  Require(crux::layout::Aligned({kMax, 1}, 8).size == kMax, "saturated size");
  const auto combined = crux::layout::UnionOf({{16, 8}, {17, 1}});
  Require(combined.size == 24 && combined.align == 8, "union tail padding");
}

void CheckTargets() {
  crux::TargetDescription itanium{};
  itanium.abi = "itanium";
  crux::TargetDescription msvc{};
  msvc.abi = "msvc";
  crux::Structure record{};
  record.c_layout = true;
  record.fields.resize(2);
  record.fields[0].annotations = {Directive("bits", 3)};
  record.fields[1].annotations = {Directive("bits", 5)};
  const std::vector<crux::StorageLayout> storage = {{1, 1}, {4, 4}};
  const auto shared = crux::layout::CStructPlaces(record, storage, itanium);
  Require(shared.fields[1].byte_offset == 0 &&
              shared.fields[1].bit_offset == 3 &&
              shared.fields[1].bit_width == 5 && shared.whole.size == 4 &&
              shared.whole.align == 4,
          "Itanium shares bitfield units across declared types");
  const auto separate = crux::layout::CStructPlaces(record, storage, msvc);
  Require(separate.fields[1].byte_offset == 4 &&
              separate.fields[1].bit_offset == 0 && separate.whole.size == 8 &&
              separate.whole.align == 4,
          "MSVC opens a new bitfield unit when the declared size changes");

  record.annotations = {Directive("packed", 2)};
  auto& field = record.fields[1];
  field.annotations = {Directive("align", 8)};
  Require(crux::layout::FieldAlignment(4, record, field, itanium) == 2,
          "Itanium pragma pack limits an explicit raise");
  Require(crux::layout::FieldAlignment(4, record, field, msvc) == 8,
          "MSVC preserves an explicit raise");
  record.annotations.front().number.reset();
  Require(crux::layout::FieldAlignment(4, record, field, itanium) == 8,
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
