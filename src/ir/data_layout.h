#ifndef AGNI_SRC_IR_DATA_LAYOUT_H_
#define AGNI_SRC_IR_DATA_LAYOUT_H_

#include <cstdint>
#include <vector>

#include "model/StorageLayout.hpp"

namespace Agni {

struct Program;
struct Type;
struct Structure;
// Natural storage of a checked value type, as lowering lays it out (64-bit
// targets). Sizes saturate just above `storage_limit`, so oversized nested
// arrays cannot overflow.
StorageLayout storage_layout(const Program& program, const Type& type);
// The layout engine's result for one laid-out non-generic record
// (LayoutReport's rows; RF2.b1 header asserts): whole storage + per field
// offset, own storage and bitfield place.
struct RecordLayout {
  struct FieldLayout {
    uint64_t offset = 0;
    StorageLayout storage;
    uint64_t bit_offset = 0, bit_width = 0;
  };
  StorageLayout whole;
  std::vector<FieldLayout> fields;
};
RecordLayout record_layout(const Program& program, const Structure& structure);

}  // namespace Agni

#endif  // AGNI_SRC_IR_DATA_LAYOUT_H_
