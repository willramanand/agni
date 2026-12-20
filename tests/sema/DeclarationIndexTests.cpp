#include "sema/DeclarationIndex.hpp"

#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#include "arch_intrinsics.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/Context.hpp"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {

static_assert(
    std::is_same_v<decltype(Program::m_CheckIndex), const CheckIndex*>);
static_assert(!std::is_copy_constructible_v<CheckIndex>);
static_assert(!std::is_move_constructible_v<CheckIndex>);
static_assert(!std::is_copy_constructible_v<DeclarationIndex>);

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

Unit& AddUnit(Program& program, std::string_view name, bool shipped = false) {
  auto& unit = *program.m_Units.emplace_back(std::make_unique<Unit>());
  unit.m_Module.m_Name = name;
  unit.m_ShippedStd = shipped;
  return unit;
}

void TestDeclarations() {
  Program program;
  auto& first = AddUnit(program, "shared");
  auto& second = AddUnit(program, "shared");
  auto& arch = AddUnit(program, arch_modules.front().path, true);
  AddUnit(program, arch_modules.front().path);
  auto& fast = AddUnit(program, k_FastMathModule, true);
  AddUnit(program, k_FastMathModule);
  auto& module = first.m_Module;
  module.m_Functions.resize(2);
  auto& function = module.m_Functions[0];
  function.m_Name = "Item.visit";
  function.m_ConformanceStatement = 0;
  module.m_Functions[1].m_Name = "visit";
  auto& other = second.m_Module.m_Functions.emplace_back();
  other.m_Name = function.m_Name;

  CheckIndex scope(program);
  const DeclarationIndex& index = scope.Declarations();
  Require(program.m_CheckIndex == &scope && !scope.BodyDeclarations(),
          "body tables published before conformance registration");
  const auto units = index.UnitsNamed("shared");
  Require(
      units.size() == 2 && units.front() == &first && units.back() == &second,
      "duplicate module order changed");
  Require(index.UnitsNamed("missing").empty(), "unknown module matched");
  Require(index.ArchOwner(0) == &arch.m_Module &&
              index.FastMathOwner() == &fast.m_Module,
          "overlay acquired a shipped module role");
  Require(index.UnitFor(module) == &first && index.UnitFor(&other) == &second &&
              index.UnitFor(&module.m_Functions.back()) == &first,
          "function range ownership mismatch");
  Require(!DeclarationIndex::IsDeclaredFunction(module, &other) &&
              !DeclarationIndex::IsDeclaredFunction(fast.m_Module, &function),
          "unrelated function matched a declaration range");

  // Registration can synthesize methods between construction and body checking.
  auto& synthesized =
      *module.m_SynthesizedMethods.emplace_back(std::make_unique<Function>());
  synthesized.m_Name = function.m_Name;
  synthesized.m_ConformanceStatement = 1;
  program.m_ConformanceMethods[{nullptr, "Item", "impl", "visit"}] = {&function,
                                                                     &module};
  scope.PrepareBodies();
  Require(scope.BodyDeclarations() == &index, "body index missing");
  const auto matches = index.FunctionsNamed(&module, "Item.visit");
  const auto methods = index.ImplementationsNamed(&module, "visit");
  Require(matches.size() == 2 && matches.front() == &function &&
              matches.back() == &synthesized && methods.size() == 2 &&
              methods.front() == &function && methods.back() == &synthesized,
          "method lookup changed declaration or synthesis order");
  Require(index.FunctionsNamed(&module, "visit").size() == 1 &&
              index.ImplementationsNamed(&second.m_Module, "visit").empty(),
          "method and function lookup were conflated");
  Require(!index.UnitFor(&synthesized) &&
              !DeclarationIndex::IsDeclaredFunction(module, &synthesized),
          "synthesized function acquired a declaration slot");
  Require(index.HasConformanceMethod("Item", "visit") &&
              !index.HasConformanceMethod("Other", "visit"),
          "conformance lookup ignored target");
}

void TestLifetime() {
  Program program;
  Source source;
  source.m_Text = "first";
  std::string original;
  {
    const CheckIndex outer(program);
    original = outer.EditHash(source);
    struct Interrupted : std::exception {};
    try {
      const CheckIndex inner(program, CheckIndex::Start::kBodies);
      Require(program.m_CheckIndex == &inner && inner.BodyDeclarations(),
              "body-only check did not install its own index");
      throw Interrupted{};
    } catch (const Interrupted&) {
      Require(program.m_CheckIndex == &outer && !outer.BodyDeclarations(),
              "failed nested check did not restore the enclosing scope");
    }
    Require(original == outer.EditHash(source), "diagnostic memo changed");
  }
  Require(!program.m_CheckIndex, "dangling index after check");
  source.m_Text = "second";
  const CheckIndex next(program);
  Require(next.EditHash(source) != original,
          "editor check reused a hash from an earlier scope");
}

}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestDeclarations();
    Agni::TestLifetime();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
