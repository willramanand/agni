#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <utility>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/effects/Capture.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/types/Construction.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {
// Same type and the same alias spellings throughout (display only, so
// operator== ignores them). Shared subtrees (element and error may name the
// same type) are compared once per (a, b) pair: a pair seen before either
// matched or is being compared further up, where a mismatch already decides the
// answer, so the walk is linear in the distinct pairs.
bool SameSpellings(const Type& a, const Type& b,
                   std::set<std::pair<const Type*, const Type*>>& seen) {
  if (&a == &b || !seen.emplace(&a, &b).second) {
    return true;
  }
  if (a.m_Form != b.m_Form || a.m_Name != b.m_Name || a.m_Spelling != b.m_Spelling ||
      a.m_LengthText != b.m_LengthText || !a.m_Element != !b.m_Element ||
      !a.m_Error != !b.m_Error || !a.m_Params != !b.m_Params) {
    return false;
  }
  if (a.m_Params) {
    if (a.m_Params->size() != b.m_Params->size()) {
      return false;
    }
    for (size_t i = 0; i < a.m_Params->size(); ++i) {
      if (!SameSpellings((*a.m_Params)[i], (*b.m_Params)[i], seen)) {
        return false;
      }
    }
  }
  return (!a.m_Element || SameSpellings(*a.m_Element, *b.m_Element, seen)) &&
         (!a.m_Error || SameSpellings(*a.m_Error, *b.m_Error, seen));
}
bool SameSpellings(const Type& a, const Type& b) {
  // Fast path: a leaf pair (no element, no error, no params: most types)
  // compares its own fields only; the set is built just for nested types, where
  // shared subtrees need it.
  if (&a == &b) {
    return true;
  }
  if (!a.m_Element && !a.m_Error && !a.m_Params && !b.m_Element && !b.m_Error &&
      !b.m_Params) {
    return a.m_Form == b.m_Form && a.m_Name == b.m_Name && a.m_Spelling == b.m_Spelling &&
           a.m_LengthText == b.m_LengthText;
  }
  std::set<std::pair<const Type*, const Type*>> seen;
  return SameSpellings(a, b, seen);
}

}  // namespace

// The enum behind a resolved `T fails E` (created by the first unit that
// resolves it, D242).
Type ResolveResultShape(Program& program, const Unit& unit, const Type& result,
                        Span span) {
  const EffectCaptureScope fx_scope(program);
  if (auto effect = fx_scope.Recorder()) {
    effect->ResultShape(result);
  }
  if (auto found = program.m_Enumerations->find(result.m_Name);
      found != program.m_Enumerations->end()) {
    auto& shape = *found->second;
    if (!program.m_Navigating) {
      if (active_body_ctx && active_body_ctx->speculative) {
        const int phase = program.m_CheckingPhase;
        const bool needs_import_phase =
            &unit != program.m_Units[0].get() && phase < shape.m_ImportPhase;
        if (program.m_RootRechecking || needs_import_phase) {
          DeferNonInstanceTask();
          return {};
        }
        return shape.m_Type;
      }
      // D242: who creates a shape (its spellings) is whoever resolves it first.
      if (&unit != program.m_Units[0].get()) {
        shape.m_ImportPhase =
            std::min(shape.m_ImportPhase, program.m_CheckingPhase);
      } else if (program.m_RootRechecking && !shape.m_RootSeen) {
        shape.m_RootSeen = true;
        const int phase = program.m_CheckingPhase;
        const bool root_first =
            phase < shape.m_ImportPhase ||
            (phase == shape.m_ImportPhase && phase == Program::k_PhaseSignatures);
        // A full check creates it from the root's spellings when the root is
        // first (a reclaimed shape must match them), else from another unit's
        // (which a reclaimed shape never holds).
        const bool alike =
            root_first ? SameSpellings(shape.m_Type, result) : !shape.m_Reclaim;
        shape.m_Reclaim = false;
        program.m_ReclaimFailed = program.m_ReclaimFailed || !alike;
      }
    }
    return shape.m_Type;
  }
  if (active_body_ctx && active_body_ctx->speculative) {
    if (!TypeMentionsParameter(result) && result.m_Element && result.m_Error) {
      DeferredInstanceRequest req;
      req.kind = DeferredInstanceRequest::Kind::kResultShape;
      req.canonical_key = result.m_Name.Str();
      req.args = {*result.m_Element, *result.m_Error};
      req.use_span = span;
      DeferInstanceTask(std::move(req));
      return {};
    }
    DeferNonInstanceTask();
    return {};
  }
  auto shape = std::make_unique<Enumeration>();
  shape->m_Name = result.m_Name;
  shape->m_ModuleName = unit.m_Module.m_Name;
  shape->m_Span = span;
  shape->m_Type = result;
  shape->m_PublicSymbol = true;
  if (!program.m_Navigating) {
    if (&unit != program.m_Units[0].get()) {
      shape->m_ImportPhase = program.m_CheckingPhase;
    } else {
      shape->m_RootSeen = true;  // created from the root's own first spellings
    }
  }
  Variant ok{"ok", span, {}}, err{"err", span, {}};
  if (result.m_Element->m_Name != "void") {
    ok.m_Fields.push_back({"payload", *result.m_Element, span, true});
  }
  err.m_Fields.push_back({"payload", *result.m_Error, span, true});
  shape->m_Variants.push_back(std::move(ok));
  shape->m_Variants.push_back(std::move(err));
  (*program.m_Enumerations)[result.m_Name] = shape.get();
  program.m_ResultShapes.push_back(std::move(shape));
  return result;
}

}  // namespace Agni
