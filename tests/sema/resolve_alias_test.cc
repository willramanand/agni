#include "sema/types/resolve_alias.h"

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/parameters.h"
#include "sema/generics/type_parameters.h"
#include "sema/types/type_limits.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestAliasScope() {
  auto program = testing::CheckModule("type Value = u32; type Id<T> = T;");
  auto& unit = *program.units.front();
  Module* owner = nullptr;
  Require(!FindGenericAlias(program, unit, "Value", &owner) && !owner,
          "ordinary alias treated as generic");
  auto* value = FindGenericAlias(program, unit, "Value", &owner, true);
  Require(value && owner == &unit.module && value->resolved &&
              value->level == 1 && value->depth == 1,
          "ordinary alias resolution lost owner or depth");
  auto* generic = FindGenericAlias(program, unit, "Id", &owner);
  Require(generic && generic->resolved && generic->generics.size() == 1,
          "generic alias template was not resolved");
  std::vector<GenericParam> outer(1);
  outer[0].name = "T";
  outer[0].type = ScopedParameter(unit, {2, 3}, "T");
  const TypeParameters scope(program, outer);
  ActiveAliasLevel(program) = 5;
  const auto expanded =
      ExpandGenericAlias(program, unit, *generic, {Type{"bool"}}, Type{"Id"});
  Require(
      expanded.name == "bool" && expanded.spelling == "Id" &&
          ActiveTypeParameters(program) == &outer &&
          ActiveAliasLevel(program) == 5,
      "generic alias expansion changed its caller or used outer parameters");
  TypeAlias broken;
  broken.name = "Broken";
  broken.span = {0, 1};
  broken.target = Type{"NoSuchType"};
  ClearThreadBail();
  ResolveAlias(program, unit, broken);
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && broken.poisoned && !broken.active && !broken.resolved &&
              ActiveTypeParameters(program) == &outer &&
              ActiveAliasLevel(program) == 5 &&
              ActiveAliasTargetsResolving(program) == 0,
          "failed alias left active state behind");
  const auto count = unit.source->m_Diagnostics.size();
  ClearThreadBail();
  ResolveAlias(program, unit, broken);
  const bool poisoned = CurrentThreadBail() == ThreadBailKind::Poisoned;
  ClearThreadBail();
  Require(poisoned && unit.source->m_Diagnostics.size() == count,
          "poisoned alias rediagnosed as a cycle");
}
void TestWorkerReplay() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  BodyCheckContext context;
  context.program = &program;
  context.unit = &unit;
  TypeAlias alias;
  alias.name = "Leaf";
  alias.target = Type{"u32"};
  ClearThreadBail();
  {
    const ScopedWorkerContext worker(context);
    ResolveAlias(program, unit, alias);
  }
  const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && context.defer_non_instance && !alias.active &&
              !alias.poisoned && !alias.resolved,
          "worker mutated unresolved alias state");
  ResolveAlias(program, unit, alias);
  context.defer_non_instance = false;
  {
    const ScopedWorkerContext worker(context);
    ResolveAlias(program, unit, alias);
  }
  Require(alias.resolved && alias.resolved->name == "u32" &&
              !context.defer_non_instance,
          "resolved alias failed worker reuse");
}
void TestTypeBudget() {
  auto program = testing::CheckModule("");
  program.type_name_bytes_start = SIZE_MAX;
  program.type_name_bytes_prior = 7;
  Require(TypeNamesSpent(program) == 7,
          "foreign interner underflow charged names");
  program.type_name_bytes_start = interned_type_name_bytes();
  program.type_name_bytes_prior = SIZE_MAX;
  const Type additional{"SomeVeryLongDistinctAliasNameForBudgetAccounting"};
  Require(!additional.name.empty() && TypeNamesSpent(program) == SIZE_MAX,
          "type name charge wrapped across rechecks");
  program.type_name_budget = 0;
  auto& unit = *program.units.front();
  TypeAlias exhausted;
  exhausted.name = "Overflow";
  exhausted.target = Type{"u32"};
  exhausted.span = {0, 1};
  ClearThreadBail();
  ResolveAlias(program, unit, exhausted);
  const bool failed = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(failed && unit.source->m_Diagnostics.back().m_Code == "E0002" &&
              exhausted.poisoned && !exhausted.active &&
              ActiveTypeNesting(program) == 0 &&
              ActiveAliasTargetsResolving(program) == 0,
          "budget failure leaked a recursive frame");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestAliasScope();
    Agni::TestWorkerReplay();
    Agni::TestTypeBudget();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
