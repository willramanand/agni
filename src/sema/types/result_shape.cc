#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <utility>

#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/worker_context.h"
#include "sema/effects/capture.h"
#include "sema/generics/parameters.h"
#include "sema/types/construction.h"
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
  if (a.form != b.form || a.name != b.name || a.spelling != b.spelling ||
      a.length_text != b.length_text || !a.element != !b.element ||
      !a.error != !b.error || !a.params != !b.params) {
    return false;
  }
  if (a.params) {
    if (a.params->size() != b.params->size()) {
      return false;
    }
    for (size_t i = 0; i < a.params->size(); ++i) {
      if (!SameSpellings((*a.params)[i], (*b.params)[i], seen)) {
        return false;
      }
    }
  }
  return (!a.element || SameSpellings(*a.element, *b.element, seen)) &&
         (!a.error || SameSpellings(*a.error, *b.error, seen));
}
bool SameSpellings(const Type& a, const Type& b) {
  // Fast path: a leaf pair (no element, no error, no params: most types)
  // compares its own fields only; the set is built just for nested types, where
  // shared subtrees need it.
  if (&a == &b) {
    return true;
  }
  if (!a.element && !a.error && !a.params && !b.element && !b.error &&
      !b.params) {
    return a.form == b.form && a.name == b.name && a.spelling == b.spelling &&
           a.length_text == b.length_text;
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
  if (auto found = program.enumerations->find(result.name);
      found != program.enumerations->end()) {
    auto& shape = *found->second;
    if (!program.navigating) {
      if (active_body_ctx && active_body_ctx->speculative) {
        const int phase = program.checking_phase;
        const bool needs_import_phase =
            &unit != program.units[0].get() && phase < shape.import_phase;
        if (program.root_rechecking || needs_import_phase) {
          DeferNonInstanceTask();
          return {};
        }
        return shape.type;
      }
      // D242: who creates a shape (its spellings) is whoever resolves it first.
      if (&unit != program.units[0].get()) {
        shape.import_phase =
            std::min(shape.import_phase, program.checking_phase);
      } else if (program.root_rechecking && !shape.root_seen) {
        shape.root_seen = true;
        const int phase = program.checking_phase;
        const bool root_first =
            phase < shape.import_phase ||
            (phase == shape.import_phase && phase == Program::phase_signatures);
        // A full check creates it from the root's spellings when the root is
        // first (a reclaimed shape must match them), else from another unit's
        // (which a reclaimed shape never holds).
        const bool alike =
            root_first ? SameSpellings(shape.type, result) : !shape.reclaim;
        shape.reclaim = false;
        program.reclaim_failed = program.reclaim_failed || !alike;
      }
    }
    return shape.type;
  }
  if (active_body_ctx && active_body_ctx->speculative) {
    if (!TypeMentionsParameter(result) && result.element && result.error) {
      DeferredInstanceRequest req;
      req.kind = DeferredInstanceRequest::Kind::kResultShape;
      req.canonical_key = result.name.str();
      req.args = {*result.element, *result.error};
      req.use_span = span;
      DeferInstanceTask(std::move(req));
      return {};
    }
    DeferNonInstanceTask();
    return {};
  }
  auto shape = std::make_unique<Enumeration>();
  shape->name = result.name;
  shape->module_name = unit.module.name;
  shape->span = span;
  shape->type = result;
  shape->public_symbol = true;
  if (!program.navigating) {
    if (&unit != program.units[0].get()) {
      shape->import_phase = program.checking_phase;
    } else {
      shape->root_seen = true;  // created from the root's own first spellings
    }
  }
  Variant ok{"ok", span, {}}, err{"err", span, {}};
  if (result.element->name != "void") {
    ok.fields.push_back({"payload", *result.element, span, true});
  }
  err.fields.push_back({"payload", *result.error, span, true});
  shape->variants.push_back(std::move(ok));
  shape->variants.push_back(std::move(err));
  (*program.enumerations)[result.name] = shape.get();
  program.result_shapes.push_back(std::move(shape));
  return result;
}

}  // namespace Agni
