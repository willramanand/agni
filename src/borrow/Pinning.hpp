#pragma once

// L10.4 flow-based pinning pass (P1-P5, E0211, structural fixed /
// @task::fixed). Single shared post-check pass invoked after borrow checking
// (and before async_transform).

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

namespace Agni::Pinning
{

enum class PinKind : uint8_t
{
    NonFixed = 0,
    Fixed = 1,
    MaybeFixed = 2,
};

// Optional test and bootstrap overrides for parameter pinning.
struct PinParamOverride
{
    // Keyed by `fn->link_name` (or `fn->name` when `link_name` is empty); 0-based
    // parameter indices treated as `pin`.
    std::unordered_map<std::string, std::vector<size_t>> m_PinParams;
};

// Monotone fixed-point classification of structural/annotated `Fixed` nominal
// types (`$op` from async fn, `@task::fixed`, structs/enums/tuples/arrays
// containing `Fixed`; stops at `own`, `&`,
// `&mut`, raw pointers, interfaces, and `fn(..)` pointers).
// NOLINTNEXTLINE(bugprone-exception-escape): std::unordered_set move allocates
// on MSVC
struct FixedIndex
{
    std::unordered_set<const Structure*> m_FixedStructs;
    std::unordered_set<const Enumeration*> m_FixedEnums;
};

auto ComputeFixedTypes(const Program& program) -> FixedIndex;

// Classifies `type` (`NonFixed`, `Fixed`, or `MaybeFixed` for unconstrained /
// `Operation`-bounded generic parameters in `current_fn`).
auto ClassifyType(const Program& program, const FixedIndex& index, const Type& type,
                  const Function* currentFn = nullptr) -> PinKind;

auto IsFixedType(const Program& program, const FixedIndex& index, const Type& type) -> bool;

// Audit #19 helper: lists `<Type>.<method>` entries on types holding
// `@task::fixed` or `Operation`-bounded fields whose `&mut self` receiver is
// not marked `pin`.
auto AuditFixedMutMethods(const Program& program, const PinParamOverride* overrides = nullptr)
    -> std::vector<std::string>;

// Runs P5 trait checks, parameter/conformance signature checks, and
// per-function flow-sensitive P1-P4 / base no-move pinning checks across all
// non-hydrated units of `program`. Emits `E0211` diagnostics directly onto each
// offending unit's `Source` and returns the number of emitted diagnostics.
auto CheckPinning(const Program& program, const Source& rootSource, const PinParamOverride* overrides = nullptr)
    -> size_t;

// Validates `pin` parameter signatures and interface conformance parity on all
// non-hydrated units of `program`, emitting `E0211` on invalid non-`&mut` or
// mismatched conformance `pin` modifiers.
auto CheckPinSignatures(const Program& program) -> size_t;

} // namespace Agni::Pinning
