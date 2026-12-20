#include "ir/data_layout.h"

#include <cstddef>
#include <vector>

#include "ir/record_layout.h"
#include "ir/type_storage.h"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni {

StorageLayout storage_layout(const Program& program, const Type& type) {
  return layout::LayoutWith(type, [&](const Type& named) {
    return program.nominal_layouts->at(named.name);
  });
}
RecordLayout record_layout(const Program& program, const Structure& structure) {
  RecordLayout out;
  out.whole = program.nominal_layouts->at(structure.type.name.str());
  StorageLayout running;
  std::vector<StorageLayout> owns;
  owns.reserve(structure.fields.size());
  for (const auto& field : structure.fields) {
    owns.push_back(layout::FieldLayout(storage_layout(program, field.type),
                                       structure, field, *program.target));
  }
  // H3.3a: bitfield records place fields by the target's C rule.
  const bool bitfields = !structure.c_union && layout::HasBitfields(structure);
  const auto places =
      bitfields ? layout::CStructPlaces(structure, owns, *program.target)
                : layout::RecordPlaces{};
  out.fields.reserve(owns.size());
  for (size_t i = 0; i < owns.size(); ++i) {
    RecordLayout::FieldLayout field{0, owns[i], 0, 0};
    // A c union member sits at 0; a struct field where the engine's rule puts
    // it.
    field.offset = structure.c_union ? 0
                   : bitfields       ? places.fields[i].byte_offset
                                     : layout::AppendField(running, owns[i]);
    if (bitfields) {
      field.bit_offset = places.fields[i].bit_offset;
      field.bit_width = places.fields[i].bit_width;
    }
    out.fields.push_back(field);
  }
  return out;
}

}  // namespace Agni
