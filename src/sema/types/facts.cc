#include "sema/types/facts.h"

#include <cstdint>
#include <utility>

#include "ir/type_storage.h"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "sema/body/worker_context.h"
namespace Agni {

// Trait-dependent facts of one distinct type, built from its parts' memoized
// facts so a deep alias (`type A4000 = A3999[1]`) costs O(1) per use instead of
// re-walking its tree per level (see ValidateArrayStorage). Valid once traits
// are final. Parameter-dependent types are computed into `ephemeral` and never
// stored in `program.type_facts` so generic bodies cannot share parameter facts
// under the same spelling.
TypeFacts& LookupTypeFacts(const Program& program, const Type& type,
                           TypeFacts& ephemeral) {
  if (auto* ctx = active_body_ctx) {
    const uint64_t key = type.name.memo_key();
    if (program.type_facts) {
      if (auto found = program.type_facts->find(key);
          found != program.type_facts->end()) {
        if (found->second.layout.has_value() && found->second.storage_valid &&
            found->second.nominal_results.has_value()) {
          return found->second;
        }
        return ctx->local_type_facts.emplace(key, found->second).first->second;
      }
    }
    if (auto found = ctx->local_type_facts.find(key);
        found != ctx->local_type_facts.end()) {
      return found->second;
    }
    TypeFacts elem_ephemeral;
    TypeFacts err_ephemeral;
    const TypeFacts* element =
        type.element && type.form != Type::Named
            ? &LookupTypeFacts(program, *type.element, elem_ephemeral)
            : nullptr;
    const TypeFacts* error =
        type.error && type.form == Type::Result
            ? &LookupTypeFacts(program, *type.error, err_ephemeral)
            : nullptr;
    TypeFacts facts;
    facts.name = type.name;
    facts.caps = Caps::Combine(type, element ? &element->caps : nullptr,
                               error ? &error->caps : nullptr);
    facts.parameter_free =
        type.form != Type::Parameter && (!element || element->parameter_free) &&
        (!error || error->parameter_free) &&
        !(type.form == Type::Named && type.traits && type.traits->parametric);
    if (!facts.parameter_free || ctx->instance_nesting > 0 ||
        !program.traits_final) {
      ephemeral = std::move(facts);
      return ephemeral;
    }
    return ctx->local_type_facts.emplace(key, std::move(facts)).first->second;
  }
  auto& memo = *program.type_facts;
  if (auto found = memo.find(type.name.memo_key()); found != memo.end()) {
    return found->second;
  }
  TypeFacts elem_ephemeral;
  TypeFacts err_ephemeral;
  const TypeFacts* element =
      type.element && type.form != Type::Named
          ? &LookupTypeFacts(program, *type.element, elem_ephemeral)
          : nullptr;
  const TypeFacts* error =
      type.error && type.form == Type::Result
          ? &LookupTypeFacts(program, *type.error, err_ephemeral)
          : nullptr;
  TypeFacts facts;
  facts.name = type.name;
  facts.caps = Caps::Combine(type, element ? &element->caps : nullptr,
                             error ? &error->caps : nullptr);
  facts.parameter_free =
      type.form != Type::Parameter && (!element || element->parameter_free) &&
      (!error || error->parameter_free) &&
      !(type.form == Type::Named && type.traits && type.traits->parametric);
  // A nested argument check can ask about an unfinished sibling or a
  // wrapper containing it. Existing hits predate this group. Publish
  // new entries only after the outer instance has finished resolving.
  if (!facts.parameter_free || program.instance_nesting > 0 ||
      !program.traits_final) {
    ephemeral = std::move(facts);
    return ephemeral;
  }
  return memo.emplace(type.name.memo_key(), std::move(facts)).first->second;
}
Caps TypeCapabilities(const Program& program, const Type& type) {
  if (program.type_facts && program.traits_final &&
      (active_body_ctx ? active_body_ctx->instance_nesting
                       : program.instance_nesting) == 0) {
    TypeFacts ephemeral;
    return LookupTypeFacts(program, type, ephemeral).caps;
  }
  return type.caps();
}
// Storage layout through the memo: computed on first need (a reference's
// referent is never laid out for the reference), then O(1).
StorageLayout MemoizedLayout(const Program& program, const Type& type) {
  TypeFacts ephemeral;
  auto& facts = LookupTypeFacts(program, type, ephemeral);
  if (!facts.layout) {
    facts.layout = layout::LayoutStep(
        type, [&](const Type& child) { return MemoizedLayout(program, child); },
        [&](const Type& named) {
          if (auto* ctx = active_body_ctx) {
            if (auto hit = ctx->layout_cache.layouts.find(named.name);
                hit != ctx->layout_cache.layouts.end()) {
              return hit->second;
            }
          }
          return program.nominal_layouts->at(named.name);
        });
  }
  return *facts.layout;
}

// L2.1 (D633): the canonical anonymous tuple structure `t` names, else null.
const Structure* TupleStructure(const Program& program, const Type& t) {
  if (t.form != Type::Named || !program.structures || !t.params) {
    return nullptr;
  }
  const auto found = program.structures->find(t.name.str());
  return found != program.structures->end() && found->second->tuple
             ? found->second
             : nullptr;
}

}  // namespace Agni
