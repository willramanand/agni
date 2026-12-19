#ifndef AGNI_SRC_IR_DATA_LAYOUT_H_
#define AGNI_SRC_IR_DATA_LAYOUT_H_

#include <cstdint>
#include <string>
#include <vector>

#include "model/storage_layout.h"

namespace crux {

struct Program;
struct Type;
struct Structure;
struct Source;
// Natural storage of a checked value type, as lowering lays it out (64-bit
// targets). Sizes saturate just above `storage_limit`, so oversized nested
// arrays cannot overflow.
StorageLayout storage_layout(const Program& program, const Type& type);
// R9 step 4: lays out an async fn's operation once async_transform gave it the
// frame's fields.
void measure_async_frame(Program& program, const Structure& op, Source& source);
// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout
// engine's result for every laid-out non-generic struct / c struct / c union of
// the non-std modules, sorted by name: {"records":[{name, kind, size, align,
// fields:[{name, offset, size, align}]}]}.
std::string layout_report(const Program& program);
// The layout engine's result for one laid-out non-generic record
// (layout_report's rows; RF2.b1 header asserts): whole storage + per field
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

// Whether `type` holds a sized array by value; valid once traits are final.
bool contains_array(const Program& program, const Type& type);

// Fills the memos lowering reads through `const Program&` (contains_array's
// per-nominal-type map) for every structure and enumeration, so lowering CGUs
// on worker threads only reads the Program (P1c 13). Call after check(), before
// lowering starts.
void settle_lowering_memos(const Program& program);

}  // namespace crux

#endif  // AGNI_SRC_IR_DATA_LAYOUT_H_
