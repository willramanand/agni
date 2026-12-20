#include "sema/generics/Bounds.hpp"

#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
std::vector<GenericParam> Parameters(const Unit& unit,
                                     std::vector<std::string> bounds) {
  std::vector<GenericParam> params(1);
  auto& p = params.front();
  p.m_Span = {0, 1};
  p.m_Name = "T";
  p.m_Type = ScopedParameter(unit, p.m_Span, p.m_Name);
  p.m_Bounds = std::move(bounds);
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
  auto& unit = *program.m_Units.front();
  Source local;
  local.m_Text = "T";
  BodyCheckContext context;
  context.program = &program;
  context.unit = &unit;
  context.task_source = &local;
  AssociatedType associated;
  associated.m_Bound = Parameters(unit, {"Plain"});
  {
    const ScopedWorkerContext worker(context);
    auto params = Parameters(unit, {"Copy", "Copy"});
    Require(Rejects(program, unit, params, BoundSite::kLocal) &&
                local.m_Diagnostics.at(0).m_Code == "E0101" &&
                local.m_Diagnostics[0].m_Message == "duplicate bound 'Copy'" &&
                unit.m_Source->m_Diagnostics.empty(),
            "worker wrote a bound diagnostic to the shared source");
    ClearThreadBail();
    (void)AssociatedTypeBound(program, unit, associated);
    const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(
        deferred && context.defer_non_instance && !associated.m_BoundResolved,
        "worker mutated the associated bound cache");
  }
  auto outer = Parameters(unit, {});
  const TypeParameters scope(program, outer);
  const auto* resolved = AssociatedTypeBound(program, unit, associated);
  Require(resolved && resolved->m_PlainBound && associated.m_BoundResolved &&
              ActiveTypeParameters(program) == &outer,
          "serial replay lost parameter context or resolved bound");
  {
    const ScopedWorkerContext worker(context);
    Require(AssociatedTypeBound(program, unit, associated) == resolved,
            "worker did not reuse resolved associated bound");
  }
  AssociatedType invalid;
  invalid.m_Bound = Parameters(unit, {"Linear"});
  ClearThreadBail();
  AssociatedTypeBound(program, unit, invalid);
  const bool rejected = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(rejected && ActiveTypeParameters(program) == &outer,
          "failed bound resolution leaked the active scope");
}
void TestDeclaredBounds() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  auto& iface = unit.m_Module.m_Interfaces.emplace_back();
  iface.m_Name = "Old";
  iface.m_ModuleName = unit.m_Module.m_Name;
  auto& annotation = iface.m_Annotations.emplace_back();
  annotation.m_Space = "lint";
  annotation.m_Name = "deprecated";
  auto params = Parameters(unit, {"Old"});
  ResolveBounds(program, unit, params, BoundSite::kLocal);
  Require(params[0].m_Interfaces.size() == 1 && unit.m_Source->m_Warnings.empty(),
          "local interface resolution changed");
  ResolveBounds(program, unit, params, BoundSite::kType);
  Require(params[0].m_Interfaces.size() == 1 &&
              unit.m_Source->m_Warnings.at(0).m_Code == "W0937",
          "declaration lost interface deprecation");
  params[0].m_Bounds.clear();
  params[0].m_CopyBound = true;
  params[0].m_Type.m_Traits.reset();
  ResolveBounds(program, unit, params, BoundSite::kLocal);
  Require(!params[0].m_Type.m_Traits,
          "local projection reset its precomputed traits");
  ResolveBounds(program, unit, params, BoundSite::kFunction);
  Require(params[0].m_Type.m_Traits && params[0].m_Type.m_Traits->m_Copyable,
          "declaration did not synchronize the inherited projection");
}
void TestClosureBounds() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  auto params = Parameters(unit, {"FnOnce"});
  params[0].m_FnBound = Type::FunctionPointer({}, Type{"u32"});
  ResolveBounds(program, unit, params, BoundSite::kFunction);
  Require(params[0].m_FnBoundOnce && params[0].m_FnSignature &&
              params[0].m_Type.BorrowParameter(),
          "function lost its closure signature");
  params[0].m_Bounds.push_back("Transfer");
  ResolveBounds(program, unit, params, BoundSite::kRefStruct);
  Require(params[0].m_FnBoundOnce && params[0].m_TransferBound &&
              !params[0].m_Type.BorrowParameter(),
          "transfer closure implied a borrow");
  Require(Rejects(program, unit, params, BoundSite::kLocal) &&
              unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
          "local bound accepted a closure");
  Require(Rejects(program, unit, params, BoundSite::kType) &&
              unit.m_Source->m_Diagnostics.back().m_Code == "E0901",
          "ordinary structure accepted a closure");
}
void TestAsyncProjections() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  auto params = Parameters(unit, {});
  Interface iface;
  auto& associated = iface.m_Types.emplace_back();
  associated.m_Name = "Item";
  associated.m_Ref = true;
  auto& method = iface.m_Requirements.emplace_back();
  method.m_Name = "get";
  method.m_AsyncFunction = true;
  method.m_Parameters.emplace_back().m_Type = Type{"Self.Item"};
  const TypeParameters scope(program, params);
  AppendAsyncOpProjections(program, params[0], params[0].m_Type, &unit, iface, {},
                           "T.");
  const auto& projected = params[0].m_Projections.at(0);
  Require(projected.m_Name == "T.get.Op" && projected.m_Type.BorrowParameter() &&
              ActiveTypeParameters(program) == &params,
          "async projection lost associated borrows or scope");
  iface.m_Poisoned = true;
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
