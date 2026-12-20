#include "sema/types/Resolve.hpp"

#include <cstddef>
#include <exception>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/DeferredChecks.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/types/Simd.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
using testing::Require;
void TestTemplates() {
  auto program =
      testing::CheckModule("struct Box<T:Copy>{value:T;} type Number = u32;");
  auto& unit = *program.m_Units.front();
  Module* owner = nullptr;
  auto [structure, enumeration] = FindTemplate(program, unit, "Box", &owner);
  Require(owner == &unit.m_Module &&
              structure == program.m_Structures->at("test.Box") && !enumeration,
          "wrong template owner");
  Type named{"Box"};
  auto args = std::make_shared<TypeArguments>(1);
  args->at(0).m_Type = Type{"Number"};
  named.m_Args = args;
  const auto first = ResolveType(program, unit, named, {1, 2});
  const auto count = program.m_Structures->size();
  const auto next = ResolveTemplateType(program, unit, named, {1, 2}, nullptr);
  Require(first == next && program.m_Structures->size() == count &&
              program.m_Structures->contains(first.m_Name) &&
              named.m_Args->at(0).m_Type.m_Name == "Number",
          "repeated generic lookup changed written arguments or instance");
  auto number = ResolveType(program, unit, Type{"Number"}, {1, 2});
  Require(DisplayWithAlias(program, number) == "Number (= u32)",
          "alias spelling lost in diagnostic");
}
void TestSimd() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  Require(SimdAlias("u8x8") && !SimdAlias("u8x08") && !SimdAlias("u8x7"),
          "compact lane spelling changed");
  Require(ResolveType(program, unit, Type{"u8x8"}, {1, 2}) ==
              Type::SimdOf(Type{"u8"}, 8),
          "compact vector resolution failed");
  std::vector<GenericParam> params(1);
  params.front().m_Name = "u8x8";
  {
    const TypeParameters scope(program, params);
    Require(ShadowsSimd(program, unit, "u8x8"),
            "vector fallback shadowed a parameter");
  }
  Require(!ShadowsSimd(program, unit, "u8x8"),
          "vector fallback remained shadowed");
  ClearThreadBail();
  SimdType(*unit.m_Source, Type{"u8"}, 65, {1, 2});
  const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
  ClearThreadBail();
  Require(stopped && unit.m_Source->m_Diagnostics.back().m_Code == "E0850",
          "invalid lane count accepted");
}
void TestWorkerStorage() {
  auto program = testing::CheckModule("");
  auto& unit = *program.m_Units.front();
  Source task;
  BodyCheckContext context;
  context.program = &program;
  context.unit = &unit;
  context.task_source = &task;
  context.instance_nesting = 1;
  context.type_nesting = std::numeric_limits<size_t>::max();
  const auto pending = program.m_DeferredStorage.size();
  {
    const ScopedWorkerContext worker(context);
    ClearThreadBail();
    ResolveType(program, unit, Type{"u32"}, {1, 2});
    const bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(stopped && task.m_Diagnostics.size() == 1 &&
                task.m_Diagnostics.front().m_Code == "E0002" &&
                context.type_nesting == std::numeric_limits<size_t>::max() &&
                context.deferred_storage.empty(),
            "type limit leaked bookkeeping or diagnostics");
    context.type_nesting = 0;
    const auto resolved = ResolveType(program, unit, Type{"u32"}, {2, 3});
    Require(context.type_nesting == 0 && context.deferred_storage.size() == 1 &&
                context.deferred_storage.front().m_Unit == &unit &&
                context.deferred_storage.front().m_Type == resolved,
            "worker failed to defer field storage after recovery");
  }
  Require(program.m_DeferredStorage.size() == pending &&
              unit.m_Source->m_Diagnostics.empty() &&
              ActiveTypeNesting(program) == 0,
          "worker storage or diagnostics escaped to the program");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestTemplates();
    Agni::TestSimd();
    Agni::TestWorkerStorage();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
