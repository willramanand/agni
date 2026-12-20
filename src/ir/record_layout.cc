#include "ir/record_layout.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/StorageLayout.hpp"
#include "target.hpp"

namespace Agni::layout {

std::uint64_t RecordAlignment(
    const std::vector<BuiltinAnnotation>& annotations) {
  for (const auto& a : annotations) {
    if (a.space == "layout" && a.name == "align" && a.number) {
      return *a.number;  // the parser proved a power of two <= 2^32, one per
                         // record (E0803)
    }
  }
  return 0;
}

StorageLayout Aligned(StorageLayout natural, std::uint64_t alignment) {
  if (alignment <= natural.align) {
    return natural;  // L2: never lowers
  }
  natural.align = alignment;
  // A saturated size (over the storage limit, refused by the caller) stays
  // saturated.
  if (natural.size <=
      std::numeric_limits<std::uint64_t>::max() - (alignment - 1)) {
    natural.size = (natural.size + alignment - 1) / alignment * alignment;
  }
  return natural;
}

StorageLayout FieldAligned(StorageLayout natural, std::uint64_t alignment) {
  natural.align = std::max(natural.align, alignment);
  return natural;
}

std::uint64_t PackedCap(const std::vector<BuiltinAnnotation>& annotations) {
  for (const auto& a : annotations) {
    if (a.space == "layout" && a.name == "packed") {
      return a.number
                 ? *a.number
                 : 1;  // power of two (parser / const fold), one per record
    }
  }
  return 0;
}

std::uint64_t FieldAlignment(std::uint64_t natural, const Structure& record,
                             const Field& field,
                             const TargetDescription& target) {
  const auto raise = RecordAlignment(field.annotations);
  const auto cap = record.c_union ? 0 : PackedCap(record.annotations);
  if (cap == 0) {
    return std::max(natural, raise);
  }
  const bool pragma = std::any_of(
      record.annotations.begin(), record.annotations.end(), [](const auto& a) {
        return a.space == "layout" && a.name == "packed" && a.number;
      });
  if (record.c_layout && pragma && std::string_view{target.abi} != "msvc") {
    return std::min(std::max(natural, raise),
                    cap);  // Itanium: the pack caps the raise (L13)
  }
  return std::max(std::min(natural, cap), raise);
}

StorageLayout FieldLayout(StorageLayout natural, const Structure& record,
                          const Field& field, const TargetDescription& target) {
  natural.align = FieldAlignment(natural.align, record, field, target);
  return natural;
}

StorageLayout UnionOf(const std::vector<StorageLayout>& members) {
  StorageLayout out{0, 1};
  for (const auto& member : members) {
    out.size = std::max(out.size, member.size);
    out.align = std::max(out.align, member.align);
  }
  return Aligned({out.size, 1}, out.align);
}

std::uint64_t BitWidth(const Field& field) {
  for (const auto& a : field.annotations) {
    if (a.space == "layout" && a.name == "bits" && a.number) {
      return *a.number;  // checker proved 1..width (E0842)
    }
  }
  return 0;
}

bool HasBitfields(const Structure& record) {
  return std::any_of(record.fields.begin(), record.fields.end(),
                     [](const Field& f) { return BitWidth(f) != 0; });
}

std::uint64_t AlignUp(std::uint64_t value, std::uint64_t align) {
  return (value + align - 1) / align * align;
}

RecordPlaces CStructPlaces(const Structure& record,
                           const std::vector<StorageLayout>& fields,
                           const TargetDescription& target) {
  RecordPlaces out;
  out.fields.resize(fields.size());
  std::uint64_t align = 1;
  if (std::string_view{target.abi} != "msvc") {
    // clang ItaniumRecordLayoutBuilder::LayoutBitField: a bitfield that would
    // cross the aligned unit of its declared type starts at the next such unit.
    // Under any pack (bare or N) clang never pads a bitfield: it straddles
    // units (D814).
    const bool packed = !record.c_union && PackedCap(record.annotations) != 0;
    std::uint64_t bits = 0;
    for (size_t i = 0; i < fields.size(); ++i) {
      const auto field = fields[i];
      const auto width = BitWidth(record.fields[i]);
      align = std::max(align, field.align);
      if (width == 0) {
        const auto offset = AlignUp((bits + 7) / 8, field.align);
        out.fields[i] = {offset, 0, 0};
        bits = (offset + field.size) * 8;
        continue;
      }
      const auto unit = field.align * 8;
      if (!packed && bits % unit + width > field.size * 8) {
        bits = AlignUp(bits, unit);
      }
      out.fields[i] = {bits / 8, bits % 8, width};
      bits += width;
    }
    out.whole = {AlignUp((bits + 7) / 8, align), align};
    return out;
  }
  // clang MicrosoftRecordLayoutBuilder::layoutBitField: units never straddle
  // and only a bitfield of the same declared size shares the open unit.
  std::uint64_t size = 0, unit_size = 0, remaining = 0;
  bool open = false;
  for (size_t i = 0; i < fields.size(); ++i) {
    const auto field = fields[i];
    const auto width = BitWidth(record.fields[i]);
    if (width != 0 && open && unit_size == field.size && width <= remaining) {
      const auto at = size * 8 - remaining;
      out.fields[i] = {at / 8, at % 8, width};
      remaining -= width;
      continue;
    }
    align = std::max(align, field.align);
    const auto offset = AlignUp(size, field.align);
    size = offset + field.size;
    open = width != 0;
    unit_size = field.size;
    remaining = open ? field.size * 8 - width : 0;
    out.fields[i] = {offset, 0, width};
  }
  out.whole = {AlignUp(size, align), align};
  return out;
}

}  // namespace Agni::layout
