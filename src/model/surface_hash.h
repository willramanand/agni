#ifndef AGNI_SRC_MODEL_SURFACE_HASH_H_
#define AGNI_SRC_MODEL_SURFACE_HASH_H_

#include "base/digest.h"

namespace crux {

// The four interface facets of one unit, in serialized order.
struct SplitSurfaceHash {
  Digest decl{};
  Digest layout{};
  Digest borrow_export{};
  Digest inline_body{};
  bool operator==(const SplitSurfaceHash&) const = default;
};

}  // namespace crux

#endif  // AGNI_SRC_MODEL_SURFACE_HASH_H_
