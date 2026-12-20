#ifndef AGNI_SRC_IR_TYPE_STORAGE_H_
#define AGNI_SRC_IR_TYPE_STORAGE_H_

#include <algorithm>
#include <cstdint>

#include "model/ReturnMove.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni {

namespace layout {
// Struct layout arithmetic, saturating just above the storage limit (no
// overflow).
inline constexpr uint64_t kSaturatedSize = storage_limit + 1;
// Returns the field's offset (--emit-layout reports it from this one rule).
inline uint64_t AppendField(StorageLayout& record, StorageLayout field) {
  // Alignment is at least 1 for every layout; the floor keeps the division
  // total.
  const auto align = std::max<uint64_t>(field.align, 1);
  auto offset = (record.size + align - 1) / align * align;
  record.size = std::min(kSaturatedSize, offset + field.size);
  record.align = std::max(record.align, align);
  return offset;
}
inline StorageLayout FinishRecord(StorageLayout record) {
  record.size = (record.size + record.align - 1) / record.align * record.align;
  return record;
}
// Storage of a type from the storage of its parts (`part` lays out an element /
// error); `nominal` lays out a named struct or enum.
template <typename Part, typename Nominal>
StorageLayout LayoutStep(const Type& type, const Part& part,
                         const Nominal& nominal) {
  if (type.form == Type::Result) {
    StorageLayout out{4, 4};
    AppendField(out, part(*type.element));
    AppendField(out, part(*type.error));
    return FinishRecord(out);
  }
  if (type.slice() || type.interface_reference() ||
      is_owned_interface_type(type)) {
    return {16, 8};  // R4d d1: an interface reference or owned interface =
                     // {data, vtable}
  }
  if (type.reference() || type.form == Type::Owner || type.pointer() ||
      type.fn_pointer() || type.null_niche()) {
    return {8, 8};  // H4.2c (D889): `T*?` = one pointer word, None = null
  }
  if (type.form == Type::Array) {
    if (type.length == Type::unsized) {
      return {};
    }
    auto element = part(*type.element);
    auto size = element.size != 0 && type.length > kSaturatedSize / element.size
                    ? kSaturatedSize
                    : element.size * type.length;
    return {size, element.align};
  }
  if (type.form == Type::Optional) {
    StorageLayout out{1, 1};
    AppendField(out, part(*type.element));
    return FinishRecord(out);
  }
  if (type.name == "void" || type.name.empty() ||
      type.form == Type::Parameter || type.form == Type::Interface) {
    // A type parameter's storage is its instance's (D115: never lowered); an
    // interface leaf exists only behind `&I` (R4d d1).
    return {};
  }
  if (auto bits = static_cast<uint64_t>(type.bits())) {
    auto bytes = (bits + 7) / 8;
    return {bytes, bytes};
  }
  if (type.simd()) {
    // H7.3 (D-H7.2, D903): `<N x T>` = N * size(T) rounded up to a power of
    // two, aligned to that size (x86-64 / riscv64 C ABI; aarch64's 16-byte cap
    // waits for H7.0b).
    return simd_layout(type);
  }
  return nominal(type);
}
template <typename Nominal>
StorageLayout LayoutWith(const Type& type, const Nominal& nominal) {
  return LayoutStep(
      type, [&](const Type& child) { return LayoutWith(child, nominal); },
      nominal);
}

}  // namespace layout

}  // namespace Agni

#endif  // AGNI_SRC_IR_TYPE_STORAGE_H_
