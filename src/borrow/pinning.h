#ifndef AGNI_SRC_BORROW_PINNING_H_
#define AGNI_SRC_BORROW_PINNING_H_

// L10.4 flow-based pinning pass (P1-P5, E0211, structural fixed /
// @task::fixed). Single shared post-check pass invoked after borrow checking
// (and before async_transform).

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "source/SourceFile.hpp"

namespace Agni::pinning {

enum class PinKind : uint8_t {
  NonFixed = 0,
  Fixed = 1,
  MaybeFixed = 2,
};

// Optional test and bootstrap overrides for parameter pinning.
struct PinParamOverride {
  // Keyed by `fn->link_name` (or `fn->name` when `link_name` is empty); 0-based
  // parameter indices treated as `pin`.
  std::unordered_map<std::string, std::vector<size_t>> pin_params;
};

// Monotone fixed-point classification of structural/annotated `Fixed` nominal
// types (`$op` from async fn, `@task::fixed`, structs/enums/tuples/arrays
// containing `Fixed`; stops at `own`, `&`,
// `&mut`, raw pointers, interfaces, and `fn(..)` pointers).
// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_set move allocates
// on MSVC
struct FixedIndex {
  std::unordered_set<const Structure*> fixed_structs;
  std::unordered_set<const Enumeration*> fixed_enums;
};

FixedIndex compute_fixed_types(const Program& program);

// Classifies `type` (`NonFixed`, `Fixed`, or `MaybeFixed` for unconstrained /
// `Operation`-bounded generic parameters in `current_fn`).
PinKind classify_type(const Program& program, const FixedIndex& index,
                      const Type& type, const Function* current_fn = nullptr);

bool is_fixed_type(const Program& program, const FixedIndex& index,
                   const Type& type);

// Audit #19 helper: lists `<Type>.<method>` entries on types holding
// `@task::fixed` or `Operation`-bounded fields whose `&mut self` receiver is
// not marked `pin`.
std::vector<std::string> audit_fixed_mut_methods(
    const Program& program, const PinParamOverride* overrides = nullptr);

// Runs P5 trait checks, parameter/conformance signature checks, and
// per-function flow-sensitive P1-P4 / base no-move pinning checks across all
// non-hydrated units of `program`. Emits `E0211` diagnostics directly onto each
// offending unit's `Source` and returns the number of emitted diagnostics.
size_t check_pinning(Program& program, Source& root_source,
                     const PinParamOverride* overrides = nullptr);

// Validates `pin` parameter signatures and interface conformance parity on all
// non-hydrated units of `program`, emitting `E0211` on invalid non-`&mut` or
// mismatched conformance `pin` modifiers.
size_t check_pin_signatures(const Program& program);

}  // namespace Agni::pinning

#endif  // AGNI_SRC_BORROW_PINNING_H_
