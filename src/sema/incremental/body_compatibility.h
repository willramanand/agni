#ifndef AGNI_SRC_SEMA_INCREMENTAL_BODY_COMPATIBILITY_H_
#define AGNI_SRC_SEMA_INCREMENTAL_BODY_COMPATIBILITY_H_

#include <cstddef>
#include <vector>

namespace crux {

struct Module;
struct Source;
struct Token;
struct Unit;

// Compare declarations and the tokens outside editable plain bodies before
// mutating checked state. Only use the replacement indices on success.
bool IsBodyOnlyCompatible(const Unit& old_unit, const Source& new_source,
                          const Module& new_module,
                          const std::vector<Token>& new_tokens,
                          std::vector<size_t>& replaceable_fn_indices);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_INCREMENTAL_BODY_COMPATIBILITY_H_
