#ifndef AGNI_SRC_MODEL_SURFACE_HASH_H_
#define AGNI_SRC_MODEL_SURFACE_HASH_H_

#include <cstdint>
#include <string_view>

#include "base/Digest.hpp"

namespace Agni {

// L4.4 (D3.3, docs/architecture/l4-3-l4-4-l4-9-incremental.md): 4-part split
// surface hash
// (`decl`, `layout`, `borrow_export`, `inline`) and per-dependency consumed
// bitmask + replacement sensitivity so importers invalidate only when a
// consumed facet or replace bit changes.
enum class SurfaceFacet : uint8_t {
  None = 0,
  Decl = 1u << 0,
  Layout = 1u << 1,
  BorrowExport = 1u << 2,
  Inline = 1u << 3,
  All = Decl | Layout | BorrowExport | Inline,
};
constexpr uint8_t surface_facet_mask(SurfaceFacet f) {
  return static_cast<uint8_t>(f);
}
constexpr bool valid_surface_mask(uint8_t mask) {
  return mask != 0 && (mask & ~surface_facet_mask(SurfaceFacet::All)) == 0;
}

// The four interface facets of one unit, in serialized order.
struct SplitSurfaceHash {
  Digest decl{};
  Digest layout{};
  Digest borrow_export{};
  Digest inline_body{};
  bool operator==(const SplitSurfaceHash&) const = default;
};

struct SurfaceDependency {
  Digest unit_key{};
  uint8_t consumed_mask = 0;  // non-zero subset of SurfaceFacet::All (1..15)
  bool replace_bit = false;   // preserves Function::replacement_calls
                              // sensitivity on borrow edits
  SplitSurfaceHash surface{};
  bool operator==(const SurfaceDependency&) const = default;
};

SplitSurfaceHash compute_split_surface_hash(std::string_view decl_text,
                                            std::string_view layout_text,
                                            std::string_view borrow_text,
                                            std::string_view inline_text);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_SURFACE_HASH_H_
