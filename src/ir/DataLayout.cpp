#include "ir/DataLayout.hpp"

#include <cstddef>
#include <vector>

#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni {

StorageLayout storage_layout(const Program& program, const Type& type) {
  return Layout::LayoutWith(type, [&](const Type& named) {
    return program.m_NominalLayouts->at(named.m_Name);
  });
}
RecordLayout record_layout(const Program& program, const Structure& structure) {
  RecordLayout out;
  out.whole = program.m_NominalLayouts->at(structure.m_Type.m_Name.Str());
  StorageLayout running;
  std::vector<StorageLayout> owns;
  owns.reserve(structure.m_Fields.size());
  for (const auto& field : structure.m_Fields) {
    owns.push_back(Layout::FieldLayout(storage_layout(program, field.m_Type),
                                       structure, field, *program.m_Target));
  }
  // H3.3a: bitfield records place fields by the target's C rule.
  const bool bitfields = !structure.m_CUnion && Layout::HasBitfields(structure);
  const auto places =
      bitfields ? Layout::CStructPlaces(structure, owns, *program.m_Target)
                : Layout::RecordPlaces{};
  out.fields.reserve(owns.size());
  for (size_t i = 0; i < owns.size(); ++i) {
    RecordLayout::FieldLayout field{0, owns[i], 0, 0};
    // A c union member sits at 0; a struct field where the engine's rule puts
    // it.
    field.offset = structure.m_CUnion ? 0
                   : bitfields       ? places.fields[i].byte_offset
                                     : Layout::AppendField(running, owns[i]);
    if (bitfields) {
      field.bit_offset = places.fields[i].bit_offset;
      field.bit_width = places.fields[i].bit_width;
    }
    out.fields.push_back(field);
  }
  return out;
}

}  // namespace Agni
