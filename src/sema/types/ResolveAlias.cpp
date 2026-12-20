#include "sema/types/ResolveAlias.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "base/DepthLimits.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/ResultPositions.hpp"
#include "sema/types/TypeLimits.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {

namespace {
size_t TypeDepth(const Type& type) {
  size_t depth = 0;
  if (type.m_Element) {
    depth = TypeDepth(*type.m_Element);
  }
  if (type.m_Error) {
    depth = std::max(depth, TypeDepth(*type.m_Error));
  }
  if (type.m_Params) {
    for (const auto& p : *type.m_Params) {
      depth = std::max(depth, TypeDepth(p));
    }
  }
  return depth + 1;
}
void FinishAlias(Program& program, Unit& owner, TypeAlias& alias,
                 size_t outer_level) {
  // Scoped like ResolveType's Nesting: a diagnostic thrown from the target must
  // not leave later uses uncharged (recovery continues with other
  // declarations).
  struct Resolving {
    size_t& count;
    explicit Resolving(size_t& value) : count(++value) {}
    Resolving(const Resolving&) = delete;
    Resolving& operator=(const Resolving&) = delete;
    ~Resolving() { --count; }
  };
  auto resolved = [&] {
    Annotations::DeprecationInfo dep_info;
    const bool self_deprecated =
        owner.m_Source &&
        Annotations::ParseLeadingDeprecation(
            owner.m_Source->m_Text, alias.m_Span.m_Start, alias.m_Span.m_End, dep_info);
    const DeprecatedSuppressGuard dep_guard(self_deprecated);
    Resolving resolving{ActiveAliasTargetsResolving(program)};
    // A generic alias's template target checks once with its parameters opaque
    // (D474); uses expand it per argument set (ExpandGenericAlias).
    const auto* outer = ActiveTypeParameters(program);
    // A module-level alias never sees outer fn / alias parameters, so a
    // non-generic alias resolved on demand from a generic alias's check clears
    // them.
    SetActiveTypeParameters(program,
                            alias.m_Generics.empty() ? nullptr : &alias.m_Generics);
    struct Restore {
      Program& program;
      const std::vector<GenericParam>* outer;
      Restore(Program& p, const std::vector<GenericParam>* o)
          : program(p), outer(o) {}
      Restore(const Restore&) = delete;
      Restore& operator=(const Restore&) = delete;
      ~Restore() { SetActiveTypeParameters(program, outer); }
    } restore{program, outer};
    // HX1.5 (L622): `type H = Op;` only names a c opaque type, like `Op` does
    // in `Op*`: a value use of H is refused where it resolves (E0607), `H*` is
    // a pointer like `Op*`.
    ActiveOpaquePointee(program) =
        alias.m_Target.m_Form == Type::Form::Named && !alias.m_Target.m_Args;
    return ResolveType(program, owner, alias.m_Target, alias.m_Span);
  }();
  if (HasThreadBail()) {
    return;
  }
  alias.m_Level = ActiveAliasLevel(program) + 1;
  ActiveAliasLevel(program) = outer_level;
  if (const auto limit = GetDepthLimits().m_Alias; alias.m_Level > limit) {
    RecordThreadStop(
        *owner.m_Source, "E0002",
        "type alias chain exceeds the compiler's stack-derived limit of " +
            std::to_string(limit),
        alias.m_Span);
    return;
  }
  alias.m_Depth = TypeDepth(resolved);
  if (alias.m_Depth > GetDepthLimits().m_Type) {
    RecordThreadStop(*owner.m_Source, "E0002", TypeNestingMessage(), alias.m_Span);
    return;
  }
  resolved.m_Spelling.Clear();
  alias.m_ResultPositions = ResultPositions(program, resolved);
  alias.m_Resolved = std::move(resolved);
  alias.m_Active = false;
}

}  // namespace
// Resolves an alias target once, in its declaring unit (imports and constants
// are the declaring module's). Diagnostics point at the declaration.
void ResolveAlias(Program& program, Unit& owner, TypeAlias& alias) {
  if (alias.m_Resolved) {
    return;
  }
  if (active_body_ctx && active_body_ctx->speculative) {
    DeferNonInstanceTask();
    return;
  }
  if (alias.m_Active) {
    RecordThreadStop(*owner.m_Source, "E0102",
                     "cyclic type alias '" + alias.m_Name + "'", alias.m_Span);
    return;
  }
  if (alias.m_Poisoned) {
    RecordThreadPoisoned();
    return;
  }
  alias.m_Active = true;
  const auto outer_level = std::exchange(ActiveAliasLevel(program), 0);
  struct AliasGuard {
    Program& program;
    TypeAlias& alias;
    size_t outer_level;
    bool active = true;
    ~AliasGuard() {
      if (!active) {
        return;
      }
      // Poisoned (D201): uses abort silently, and the stale `active` mark
      // cannot later report a cycle that is not there.
      alias.m_Active = false;
      alias.m_Poisoned = true;
      ActiveAliasLevel(program) = outer_level;
    }
  } guard{program, alias, outer_level};
  FinishAlias(program, owner, alias, outer_level);
  if (HasThreadBail()) {
    return;
  }
  guard.active = false;
}
// R4c c5 slice 2 (D474): `V<u8>` with `type V<T> = Pair<T, T>;` re-resolves the
// alias's written target in its own unit with each parameter bound to its
// argument, so every use is the type it spells (`Pair<u8, u8>`, an ordinary
// instance) and spends nesting / name / result budgets like that spelling. The
// template check (ResolveAlias) already ran.
Type ExpandGenericAlias(Program& program, Unit& owner, const TypeAlias& alias,
                        std::vector<Type> args, const Type& use) {
  std::vector<GenericParam> bound = alias.m_Generics;
  for (size_t i = 0; i < bound.size(); ++i) {
    bound[i].m_Type = std::move(args[i]);
  }
  const TypeParameters scope(program, bound);
  const DeprecatedSuppressGuard dep_guard(true);
  ActiveAliasLevel(program) = std::max(ActiveAliasLevel(program), alias.m_Level);
  auto expanded = ResolveType(program, owner, alias.m_Target, alias.m_Span);
  if (HasThreadBail()) {
    return Type{};
  }
  expanded.m_Spelling = use.m_Name;
  return expanded;
}
// The generic alias a type path names (no reports; null when it names something
// else). `any`: a non-generic alias too (RF2.d.2, F-031).
TypeAlias* FindGenericAlias(Program& program, Unit& unit,
                            const std::string& name, Module** owner, bool any) {
  Module* target = &unit.m_Module;
  std::string member = name;
  if (auto selected = FindModuleMember(program, unit, member)) {
    target = selected->first;
    member = selected->second;
  } else if (member.find('.') != std::string::npos) {
    return nullptr;
  }
  auto* found = FindAlias(*target, member);
  if (!found || (found->m_Generics.empty() && !any)) {
    return nullptr;
  }
  *owner = target;
  return found;
}

}  // namespace Agni
