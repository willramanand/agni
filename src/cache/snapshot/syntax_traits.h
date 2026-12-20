#ifndef AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_TRAITS_H_
#define AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_TRAITS_H_

#include <cstdint>

#include "language/LangItems.hpp"
#include "model/Traits.hpp"

namespace Agni::syntax_codec_internal {

inline uint32_t PackTraits(const TypeTraits& t) noexcept {
  uint32_t bits = (static_cast<uint32_t>(t.literal) & 0xFu) << 20u;
  if (t.copyable) {
    bits |= (1u << 0);
  }
  if (t.cleanup) {
    bits |= (1u << 1);
  }
  if (t.destructor) {
    bits |= (1u << 2);
  }
  if (t.enumeration) {
    bits |= (1u << 3);
  }
  if (t.results) {
    bits |= (1u << 4);
  }
  if (t.parametric) {
    bits |= (1u << 5);
  }
  if (t.never_drops) {
    bits |= (1u << 6);
  }
  if (t.interior_root) {
    bits |= (1u << 7);
  }
  if (t.interior) {
    bits |= (1u << 8);
  }
  if (t.borrows) {
    bits |= (1u << 9);
  }
  if (t.mutable_borrows) {
    bits |= (1u << 10);
  }
  if (t.loan_drop) {
    bits |= (1u << 11);
  }
  if (t.linear_root) {
    bits |= (1u << 12);
  }
  if (t.linear) {
    bits |= (1u << 13);
  }
  if (t.released_linear) {
    bits |= (1u << 14);
  }
  if (t.share) {
    bits |= (1u << 15);
  }
  if (t.transfer) {
    bits |= (1u << 16);
  }
  if (t.reload_safe) {
    bits |= (1u << 17);
  }
  if (t.plain) {
    bits |= (1u << 18);
  }
  if (t.zero_valid) {
    bits |= (1u << 19);
  }
  if (t.fixed) {
    bits |= (1u << 24);
  }
  return bits;
}

inline TypeTraits UnpackTraits(uint32_t bits) noexcept {
  TypeTraits t;
  t.literal = static_cast<LiteralRole>((bits >> 20u) & 0xFu);
  t.copyable = (bits & (1u << 0)) != 0;
  t.cleanup = (bits & (1u << 1)) != 0;
  t.destructor = (bits & (1u << 2)) != 0;
  t.enumeration = (bits & (1u << 3)) != 0;
  t.results = (bits & (1u << 4)) != 0;
  t.parametric = (bits & (1u << 5)) != 0;
  t.never_drops = (bits & (1u << 6)) != 0;
  t.interior_root = (bits & (1u << 7)) != 0;
  t.interior = (bits & (1u << 8)) != 0;
  t.borrows = (bits & (1u << 9)) != 0;
  t.mutable_borrows = (bits & (1u << 10)) != 0;
  t.loan_drop = (bits & (1u << 11)) != 0;
  t.linear_root = (bits & (1u << 12)) != 0;
  t.linear = (bits & (1u << 13)) != 0;
  t.released_linear = (bits & (1u << 14)) != 0;
  t.share = (bits & (1u << 15)) != 0;
  t.transfer = (bits & (1u << 16)) != 0;
  t.reload_safe = (bits & (1u << 17)) != 0;
  t.plain = (bits & (1u << 18)) != 0;
  t.zero_valid = (bits & (1u << 19)) != 0;
  t.fixed = (bits & (1u << 24)) != 0;
  return t;
}

}  // namespace Agni::syntax_codec_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SYNTAX_TRAITS_H_
