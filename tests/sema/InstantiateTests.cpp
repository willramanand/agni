#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/VoidResult.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestConstruction() {
  auto program = testing::CheckModule(
      "struct Box<T: Copy>{field:T;} enum Maybe<T: Copy>{some{field:T},none}");
  auto& unit = *program.m_Units.at(0);
  auto& box = unit.m_Module.m_Structures.at(0);
  auto& maybe = unit.m_Module.m_Enumerations.at(0);
  const Type arg{"u32"};
  const Type record = InstantiateType(program, &box, nullptr, {arg}, &unit, {});
  const Type variant =
      InstantiateType(program, nullptr, &maybe, {arg}, &unit, {});
  const size_t bytes = program.m_InstanceNameBytes;
  Require(InstantiateType(program, &box, nullptr, {arg}, &unit, {}) == record &&
              InstantiateType(program, nullptr, &maybe, {arg}, &unit, {}) ==
                  variant &&
              program.m_InstanceNameBytes == bytes,
          "repeated instantiation changed identity");
  auto* structure = program.m_Structures->at(record.m_Name.Str());
  auto* enumeration = program.m_Enumerations->at(variant.m_Name.Str());
  Require(structure->m_Fields.at(0).m_Type == arg &&
              enumeration->m_Variants.at(0).m_Fields.at(0).m_Type == arg &&
              StructureHasNoPadding(program, *structure),
          "failed to settle substituted fields");
  Require(!program.m_TypeParameters && !program.m_InstanceNesting &&
              program.m_UnsettledInstances.empty(),
          "unfinished instance escaped");
  BodyCheckContext context;
  context.speculative = true;
  ClearThreadBail();
  {
    const ScopedWorkerContext worker(context);
    (void)InstantiateType(program, &box, nullptr, {Type{"u64"}}, &unit, {});
  }
  const bool deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
  ClearThreadBail();
  Require(deferred && context.miss_request &&
              context.miss_request->args.at(0).m_Name == "u64" &&
              program.m_InstanceNameBytes == bytes,
          "worker did not defer new instance");
  program.m_UnsettledInstances = {record.m_Name.Str(), variant.m_Name.Str()};
  DiscardPendingInstances(program);
  Require(structure->m_Poisoned && enumeration->m_Poisoned &&
              program.m_UnsettledInstances.empty(),
          "discard did not poison entire group");
  ClearThreadBail();
  InstantiateType(program, &box, nullptr, {arg}, &unit, {});
  const bool poisoned = CurrentThreadBail() == ThreadBailKind::Poisoned;
  ClearThreadBail();
  Require(poisoned, "reused poisoned instance");
}
void TestDeferredBounds() {
  Program program;
  auto unit = testing::ParseModule("", "test", false);
  std::vector<GenericParam> generics(2);
  generics[1].m_Name = "T";
  generics[1].m_CopyBound = true;
  Type value{"test.Later"};
  value.m_Traits = std::make_shared<TypeTraits>();
  CheckInstanceBounds(program, generics, {Type{"u32"}, value}, "Holder", *unit,
                      {2, 3});
  Require(program.m_DeferredBounds.size() == 1 &&
              program.m_DeferredBounds[0].m_ParamIndices.size() == 1 &&
              program.m_DeferredBounds[0].m_ParamIndices[0] == 1,
          "wrong deferred arguments");
  program.m_TraitsFinal = true;
  RecheckBounds(program, program.m_DeferredBounds[0]);
  Require(
      program.m_DeferredBounds.size() == 1 && unit->m_Source->m_Diagnostics.empty(),
      "successful retry deferred again");
}
void TestFailureContext() {
  Program program;
  Source source;
  Source caller;
  source.m_Text = "field";
  caller.m_Text = "use";
  ClearThreadBail();
  {
    const DeprecatedOwnerGuard owner(&source);
    const DeprecatedOwnerGuard nested(nullptr);
    const DeprecatedSuppressGuard suppress;
    const DeprecatedSuppressGuard keep(false);
    Require(DeprecatedOwnerGuard::Owner() == &source &&
                DeprecatedSuppressGuard::Suppressed(),
            "nested owner lost");
    const VoidResultUse callback(program, caller, {1, 2}, nullptr, nullptr);
    VoidResultUse::Fail(program, source, {2, 3}, ValueRequirement::Kind::Field);
  }
  bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(stopped && !DeprecatedSuppressGuard::Suppressed() &&
              !DeprecatedOwnerGuard::Owner(),
          "deprecation scope leak");
  Require(caller.m_Diagnostics.size() == 1 &&
              caller.m_Diagnostics.at(0).m_Span.m_Start == 1 &&
              caller.m_Diagnostics[0].m_Related.size() == 1 &&
              source.m_Diagnostics.empty(),
          "error routed to wrong site");
  ClearThreadBail();
  VoidResultUse::Fail(program, source, {2, 3}, ValueRequirement::Kind::Field);
  stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(stopped && source.m_Diagnostics.size() == 1 &&
              source.m_Diagnostics[0].m_Message ==
                  "struct fields cannot have type void",
          "caller context escaped");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestConstruction();
    Agni::TestDeferredBounds();
    Agni::TestFailureContext();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
