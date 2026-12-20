#include "sema/types/Facts.hpp"

#include <cstdint>
#include <utility>

#include "ir/type_storage.h"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeFacts.hpp"
#include "sema/body/WorkerContext.hpp"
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
    const uint64_t key = type.m_Name.MemoKey();
    if (program.m_TypeFacts) {
      if (auto found = program.m_TypeFacts->find(key);
          found != program.m_TypeFacts->end()) {
        if (found->second.m_Layout.has_value() && found->second.m_StorageValid &&
            found->second.m_NominalResults.has_value()) {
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
        type.m_Element && type.m_Form != Type::Form::Named
            ? &LookupTypeFacts(program, *type.m_Element, elem_ephemeral)
            : nullptr;
    const TypeFacts* error =
        type.m_Error && type.m_Form == Type::Form::Result
            ? &LookupTypeFacts(program, *type.m_Error, err_ephemeral)
            : nullptr;
    TypeFacts facts;
    facts.m_Name = type.m_Name;
    facts.m_Caps = Caps::Combine(type, element ? &element->m_Caps : nullptr,
                               error ? &error->m_Caps : nullptr);
    facts.m_ParameterFree =
        type.m_Form != Type::Form::Parameter && (!element || element->m_ParameterFree) &&
        (!error || error->m_ParameterFree) &&
        !(type.m_Form == Type::Form::Named && type.m_Traits && type.m_Traits->m_Parametric);
    if (!facts.m_ParameterFree || ctx->instance_nesting > 0 ||
        !program.m_TraitsFinal) {
      ephemeral = std::move(facts);
      return ephemeral;
    }
    return ctx->local_type_facts.emplace(key, std::move(facts)).first->second;
  }
  auto& memo = *program.m_TypeFacts;
  if (auto found = memo.find(type.m_Name.MemoKey()); found != memo.end()) {
    return found->second;
  }
  TypeFacts elem_ephemeral;
  TypeFacts err_ephemeral;
  const TypeFacts* element =
      type.m_Element && type.m_Form != Type::Form::Named
          ? &LookupTypeFacts(program, *type.m_Element, elem_ephemeral)
          : nullptr;
  const TypeFacts* error =
      type.m_Error && type.m_Form == Type::Form::Result
          ? &LookupTypeFacts(program, *type.m_Error, err_ephemeral)
          : nullptr;
  TypeFacts facts;
  facts.m_Name = type.m_Name;
  facts.m_Caps = Caps::Combine(type, element ? &element->m_Caps : nullptr,
                             error ? &error->m_Caps : nullptr);
  facts.m_ParameterFree =
      type.m_Form != Type::Form::Parameter && (!element || element->m_ParameterFree) &&
      (!error || error->m_ParameterFree) &&
      !(type.m_Form == Type::Form::Named && type.m_Traits && type.m_Traits->m_Parametric);
  // A nested argument check can ask about an unfinished sibling or a
  // wrapper containing it. Existing hits predate this group. Publish
  // new entries only after the outer instance has finished resolving.
  if (!facts.m_ParameterFree || program.m_InstanceNesting > 0 ||
      !program.m_TraitsFinal) {
    ephemeral = std::move(facts);
    return ephemeral;
  }
  return memo.emplace(type.m_Name.MemoKey(), std::move(facts)).first->second;
}
Caps TypeCapabilities(const Program& program, const Type& type) {
  if (program.m_TypeFacts && program.m_TraitsFinal &&
      (active_body_ctx ? active_body_ctx->instance_nesting
                       : program.m_InstanceNesting) == 0) {
    TypeFacts ephemeral;
    return LookupTypeFacts(program, type, ephemeral).m_Caps;
  }
  return type.Caps();
}
// Storage layout through the memo: computed on first need (a reference's
// referent is never laid out for the reference), then O(1).
StorageLayout MemoizedLayout(const Program& program, const Type& type) {
  TypeFacts ephemeral;
  auto& facts = LookupTypeFacts(program, type, ephemeral);
  if (!facts.m_Layout) {
    facts.m_Layout = layout::LayoutStep(
        type, [&](const Type& child) { return MemoizedLayout(program, child); },
        [&](const Type& named) {
          if (auto* ctx = active_body_ctx) {
            if (auto hit = ctx->layout_cache.layouts.find(named.m_Name);
                hit != ctx->layout_cache.layouts.end()) {
              return hit->second;
            }
          }
          return program.m_NominalLayouts->at(named.m_Name);
        });
  }
  return *facts.m_Layout;
}

// L2.1 (D633): the canonical anonymous tuple structure `t` names, else null.
const Structure* TupleStructure(const Program& program, const Type& t) {
  if (t.m_Form != Type::Form::Named || !program.m_Structures || !t.m_Params) {
    return nullptr;
  }
  const auto found = program.m_Structures->find(t.m_Name.Str());
  return found != program.m_Structures->end() && found->second->m_Tuple
             ? found->second
             : nullptr;
}

}  // namespace Agni
