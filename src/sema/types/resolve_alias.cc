#include "sema/types/resolve_alias.h"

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
#include "sema/body/worker_context.h"
#include "sema/generics/type_parameters.h"
#include "sema/member_lookup.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/types/aliases.h"
#include "sema/types/resolve.h"
#include "sema/types/result_positions.h"
#include "sema/types/type_limits.h"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

namespace Agni {

namespace {
size_t TypeDepth(const Type& type) {
  size_t depth = 0;
  if (type.element) {
    depth = TypeDepth(*type.element);
  }
  if (type.error) {
    depth = std::max(depth, TypeDepth(*type.error));
  }
  if (type.params) {
    for (const auto& p : *type.params) {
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
    annotations::DeprecationInfo dep_info;
    const bool self_deprecated =
        owner.source &&
        annotations::ParseLeadingDeprecation(
            owner.source->m_Text, alias.span.m_Start, alias.span.m_End, dep_info);
    const DeprecatedSuppressGuard dep_guard(self_deprecated);
    Resolving resolving{ActiveAliasTargetsResolving(program)};
    // A generic alias's template target checks once with its parameters opaque
    // (D474); uses expand it per argument set (ExpandGenericAlias).
    const auto* outer = ActiveTypeParameters(program);
    // A module-level alias never sees outer fn / alias parameters, so a
    // non-generic alias resolved on demand from a generic alias's check clears
    // them.
    SetActiveTypeParameters(program,
                            alias.generics.empty() ? nullptr : &alias.generics);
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
        alias.target.form == Type::Named && !alias.target.args;
    return ResolveType(program, owner, alias.target, alias.span);
  }();
  if (HasThreadBail()) {
    return;
  }
  alias.level = ActiveAliasLevel(program) + 1;
  ActiveAliasLevel(program) = outer_level;
  if (const auto limit = GetDepthLimits().m_Alias; alias.level > limit) {
    RecordThreadStop(
        *owner.source, "E0002",
        "type alias chain exceeds the compiler's stack-derived limit of " +
            std::to_string(limit),
        alias.span);
    return;
  }
  alias.depth = TypeDepth(resolved);
  if (alias.depth > GetDepthLimits().m_Type) {
    RecordThreadStop(*owner.source, "E0002", TypeNestingMessage(), alias.span);
    return;
  }
  resolved.spelling.Clear();
  alias.result_positions = ResultPositions(program, resolved);
  alias.resolved = std::move(resolved);
  alias.active = false;
}

}  // namespace
// Resolves an alias target once, in its declaring unit (imports and constants
// are the declaring module's). Diagnostics point at the declaration.
void ResolveAlias(Program& program, Unit& owner, TypeAlias& alias) {
  if (alias.resolved) {
    return;
  }
  if (active_body_ctx && active_body_ctx->speculative) {
    DeferNonInstanceTask();
    return;
  }
  if (alias.active) {
    RecordThreadStop(*owner.source, "E0102",
                     "cyclic type alias '" + alias.name + "'", alias.span);
    return;
  }
  if (alias.poisoned) {
    RecordThreadPoisoned();
    return;
  }
  alias.active = true;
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
      alias.active = false;
      alias.poisoned = true;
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
  std::vector<GenericParam> bound = alias.generics;
  for (size_t i = 0; i < bound.size(); ++i) {
    bound[i].type = std::move(args[i]);
  }
  const TypeParameters scope(program, bound);
  const DeprecatedSuppressGuard dep_guard(true);
  ActiveAliasLevel(program) = std::max(ActiveAliasLevel(program), alias.level);
  auto expanded = ResolveType(program, owner, alias.target, alias.span);
  if (HasThreadBail()) {
    return Type{};
  }
  expanded.spelling = use.name;
  return expanded;
}
// The generic alias a type path names (no reports; null when it names something
// else). `any`: a non-generic alias too (RF2.d.2, F-031).
TypeAlias* FindGenericAlias(Program& program, Unit& unit,
                            const std::string& name, Module** owner, bool any) {
  Module* target = &unit.module;
  std::string member = name;
  if (auto selected = FindModuleMember(program, unit, member)) {
    target = selected->first;
    member = selected->second;
  } else if (member.find('.') != std::string::npos) {
    return nullptr;
  }
  auto* found = FindAlias(*target, member);
  if (!found || (found->generics.empty() && !any)) {
    return nullptr;
  }
  *owner = target;
  return found;
}

}  // namespace Agni
