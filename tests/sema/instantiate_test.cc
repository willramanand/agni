#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "checked_module.h"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/worker_context.h"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/settle_instances.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/types/construction.h"
#include "sema/types/void_result.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestConstruction() {
  auto program = testing::CheckModule(
      "struct Box<T: Copy>{field:T;} enum Maybe<T: Copy>{some{field:T},none}");
  auto& unit = *program.units.at(0);
  auto& box = unit.module.structures.at(0);
  auto& maybe = unit.module.enumerations.at(0);
  const Type arg{"u32"};
  const Type record = InstantiateType(program, &box, nullptr, {arg}, &unit, {});
  const Type variant =
      InstantiateType(program, nullptr, &maybe, {arg}, &unit, {});
  const size_t bytes = program.instance_name_bytes;
  Require(InstantiateType(program, &box, nullptr, {arg}, &unit, {}) == record &&
              InstantiateType(program, nullptr, &maybe, {arg}, &unit, {}) ==
                  variant &&
              program.instance_name_bytes == bytes,
          "repeated instantiation changed identity");
  auto* structure = program.structures->at(record.name.str());
  auto* enumeration = program.enumerations->at(variant.name.str());
  Require(structure->fields.at(0).type == arg &&
              enumeration->variants.at(0).fields.at(0).type == arg &&
              StructureHasNoPadding(program, *structure),
          "failed to settle substituted fields");
  Require(!program.type_parameters && !program.instance_nesting &&
              program.unsettled_instances.empty(),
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
              context.miss_request->args.at(0).name == "u64" &&
              program.instance_name_bytes == bytes,
          "worker did not defer new instance");
  program.unsettled_instances = {record.name.str(), variant.name.str()};
  DiscardPendingInstances(program);
  Require(structure->poisoned && enumeration->poisoned &&
              program.unsettled_instances.empty(),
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
  generics[1].name = "T";
  generics[1].copy_bound = true;
  Type value{"test.Later"};
  value.traits = std::make_shared<TypeTraits>();
  CheckInstanceBounds(program, generics, {Type{"u32"}, value}, "Holder", *unit,
                      {2, 3});
  Require(program.deferred_bounds.size() == 1 &&
              program.deferred_bounds[0].param_indices.size() == 1 &&
              program.deferred_bounds[0].param_indices[0] == 1,
          "wrong deferred arguments");
  program.traits_final = true;
  RecheckBounds(program, program.deferred_bounds[0]);
  Require(
      program.deferred_bounds.size() == 1 && unit->source->m_Diagnostics.empty(),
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
    VoidResultUse::Fail(program, source, {2, 3}, ValueRequirement::Field);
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
  VoidResultUse::Fail(program, source, {2, 3}, ValueRequirement::Field);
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
