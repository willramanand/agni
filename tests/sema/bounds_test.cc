#include "sema/generics/bounds.h"

#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/parameters.h"
#include "sema/generics/self_types.h"
#include "sema/generics/type_parameters.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
std::vector<GenericParam> Parameters(const Unit& unit,
                                     std::vector<std::string> bounds) {
  std::vector<GenericParam> params(1);
  auto& p = params.front();
  p.span = {0, 1};
  p.name = "T";
  p.type = ScopedParameter(unit, p.span, p.name);
  p.bounds = std::move(bounds);
  return params;
}
bool Rejects(Program& program, Unit& unit, std::vector<GenericParam>& params,
             BoundSite site) {
  ClearThreadBail();
  ResolveBounds(program, unit, params, site);
  const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  return stopped;
}
void TestLocalBounds() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  Source local;
  local.m_Text = "T";
  BodyCheckContext context;
  context.program = &program;
  context.unit = &unit;
  context.task_source = &local;
  AssociatedType associated;
  associated.bound = Parameters(unit, {"Plain"});
  {
    const ScopedWorkerContext worker(context);
    auto params = Parameters(unit, {"Copy", "Copy"});
    Require(Rejects(program, unit, params, BoundSite::kLocal) &&
                local.m_Diagnostics.at(0).m_Code == "E0101" &&
                local.m_Diagnostics[0].m_Message == "duplicate bound 'Copy'" &&
                unit.source->m_Diagnostics.empty(),
            "worker wrote a bound diagnostic to the shared source");
    ClearThreadBail();
    (void)AssociatedTypeBound(program, unit, associated);
    const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(
        deferred && context.defer_non_instance && !associated.bound_resolved,
        "worker mutated the associated bound cache");
  }
  auto outer = Parameters(unit, {});
  const TypeParameters scope(program, outer);
  const auto* resolved = AssociatedTypeBound(program, unit, associated);
  Require(resolved && resolved->plain_bound && associated.bound_resolved &&
              ActiveTypeParameters(program) == &outer,
          "serial replay lost parameter context or resolved bound");
  {
    const ScopedWorkerContext worker(context);
    Require(AssociatedTypeBound(program, unit, associated) == resolved,
            "worker did not reuse resolved associated bound");
  }
  AssociatedType invalid;
  invalid.bound = Parameters(unit, {"Linear"});
  ClearThreadBail();
  AssociatedTypeBound(program, unit, invalid);
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && ActiveTypeParameters(program) == &outer,
          "failed bound resolution leaked the active scope");
}
void TestDeclaredBounds() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  auto& iface = unit.module.interfaces.emplace_back();
  iface.name = "Old";
  iface.module_name = unit.module.name;
  auto& annotation = iface.annotations.emplace_back();
  annotation.space = "lint";
  annotation.name = "deprecated";
  auto params = Parameters(unit, {"Old"});
  ResolveBounds(program, unit, params, BoundSite::kLocal);
  Require(params[0].interfaces.size() == 1 && unit.source->m_Warnings.empty(),
          "local interface resolution changed");
  ResolveBounds(program, unit, params, BoundSite::kType);
  Require(params[0].interfaces.size() == 1 &&
              unit.source->m_Warnings.at(0).m_Code == "W0937",
          "declaration lost interface deprecation");
  params[0].bounds.clear();
  params[0].copy_bound = true;
  params[0].type.traits.reset();
  ResolveBounds(program, unit, params, BoundSite::kLocal);
  Require(!params[0].type.traits,
          "local projection reset its precomputed traits");
  ResolveBounds(program, unit, params, BoundSite::kFunction);
  Require(params[0].type.traits && params[0].type.traits->copyable,
          "declaration did not synchronize the inherited projection");
}
void TestClosureBounds() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  auto params = Parameters(unit, {"FnOnce"});
  params[0].fn_bound = Type::function_pointer({}, Type{"u32"});
  ResolveBounds(program, unit, params, BoundSite::kFunction);
  Require(params[0].fn_bound_once && params[0].fn_signature &&
              params[0].type.borrow_parameter(),
          "function lost its closure signature");
  params[0].bounds.push_back("Transfer");
  ResolveBounds(program, unit, params, BoundSite::kRefStruct);
  Require(params[0].fn_bound_once && params[0].transfer_bound &&
              !params[0].type.borrow_parameter(),
          "transfer closure implied a borrow");
  Require(Rejects(program, unit, params, BoundSite::kLocal) &&
              unit.source->m_Diagnostics.back().m_Code == "E0901",
          "local bound accepted a closure");
  Require(Rejects(program, unit, params, BoundSite::kType) &&
              unit.source->m_Diagnostics.back().m_Code == "E0901",
          "ordinary structure accepted a closure");
}
void TestAsyncProjections() {
  auto program = testing::CheckModule("");
  auto& unit = *program.units.front();
  auto params = Parameters(unit, {});
  Interface iface;
  auto& associated = iface.types.emplace_back();
  associated.name = "Item";
  associated.ref = true;
  auto& method = iface.requirements.emplace_back();
  method.name = "get";
  method.async_function = true;
  method.parameters.emplace_back().type = Type{"Self.Item"};
  const TypeParameters scope(program, params);
  AppendAsyncOpProjections(program, params[0], params[0].type, &unit, iface, {},
                           "T.");
  const auto& projected = params[0].projections.at(0);
  Require(projected.name == "T.get.Op" && projected.type.borrow_parameter() &&
              ActiveTypeParameters(program) == &params,
          "async projection lost associated borrows or scope");
  iface.poisoned = true;
  Require(!AsyncRequirementBorrows(program, &unit, iface, method),
          "poisoned async requirement reported borrows");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestLocalBounds();
    Agni::TestDeclaredBounds();
    Agni::TestClosureBounds();
    Agni::TestAsyncProjections();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
