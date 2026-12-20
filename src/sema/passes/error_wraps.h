#ifndef AGNI_SRC_SEMA_PASSES_ERROR_WRAPS_H_
#define AGNI_SRC_SEMA_PASSES_ERROR_WRAPS_H_

#include "sema/passes/declaration_recovery.h"

namespace crux {

struct Enumeration;
struct Field;
struct Source;

// R4b b3 (spec 8): a wrap target is an exact nominal type (optional / reference
// / owner / pointer / array / Result targets: E0305), wrapped by one variant
// only (E0304); a type parameter target only as the sole `wraps` variant, so no
// instance wraps a type twice (D-C210: checked here, at the declaration).

[[nodiscard]] SemaBailKind CheckWrapTarget(Source& source, const Field& cause);
[[nodiscard]] SemaBailKind CheckWraps(Source& source,
                                      const Enumeration& enumeration);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_PASSES_ERROR_WRAPS_H_
