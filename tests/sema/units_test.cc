#include "sema/passes/units.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

#include "model/Arena.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/passes/prepare.h"
#include "source/SourceFile.hpp"

namespace Agni {
namespace {
void Require(bool value, const char* message) {
  if (!value) {
    throw std::runtime_error(message);
  }
}

Program MakeProgram() {
  Program program;
  for (size_t i = 0; i < 4; ++i) {
    auto& unit = *program.units.emplace_back(std::make_unique<Unit>());
    unit.storage = std::make_unique<Source>();
    unit.source = unit.storage.get();
    unit.source->m_Text = "module example;";
  }
  program.order = {3, 1, 2, 0};
  return program;
}

void TestOrders() {
  auto program = MakeProgram();
  {
    const PhaseUnits full(program, CheckScope::kFull);
    Require(std::ranges::equal(full.DeclarationOrder(),
                               std::vector<size_t>{0, 1, 2, 3}) &&
                &full.DependencyOrder() == &program.order &&
                !full.HasHydrated() && !full.RetainEntryChecks(),
            "ordinary check changed loader order");
    PrepareCheck(program, full);
    Require(program.structures && program.enumerations &&
                program.type_name_bytes_prior == 0,
            "full check did not create fresh nominal tables");
  }
  program.units[1]->snapshot_hydrated = true;
  program.units[3]->snapshot_hydrated = true;
  program.type_name_bytes_full = 41;
  const auto* structures = program.structures.get();
  const auto* enumerations = program.enumerations.get();
  {
    const PhaseUnits snapshot(program, CheckScope::kDependencySnapshot);
    Require(snapshot.HasHydrated() && snapshot.RetainEntryChecks() &&
                std::ranges::equal(snapshot.DeclarationOrder(),
                                   std::vector<size_t>{0, 2}) &&
                snapshot.DependencyOrder() == std::vector<size_t>{2, 0},
            "snapshot filtering or entry retention changed");
    PrepareCheck(program, snapshot);
    Require(program.structures.get() == structures &&
                program.enumerations.get() == enumerations &&
                program.type_name_bytes_prior == 41,
            "snapshot state was discarded");
  }
  const PhaseUnits root(program, CheckScope::kRootOnly);
  Require(
      root.RootOnly() && !root.HasHydrated() &&
          std::ranges::equal(root.DeclarationOrder(), std::vector<size_t>{0}) &&
          root.DependencyOrder() == std::vector<size_t>{0},
      "root-only check visited dependencies");
  program.type_name_budget = Program::minimum_type_name_budget + 1;
  program.alias_result_budget = Program::minimum_alias_result_budget + 1;
  PrepareCheck(program, root);
  Require(
      program.root_rechecking && program.type_name_bytes_prior == 41 &&
          program.type_name_budget == Program::minimum_type_name_budget &&
          program.alias_result_budget == Program::minimum_alias_result_budget,
      "root check did not reset budgets");
}

void TestNestedVisits() {
  auto program = MakeProgram();
  auto& first = *program.units[0];
  auto& second = *program.units[1];
  const auto* initial = current_ast_arena;
  Module edited;
  {
    const ScopedUnitVisit outer(program, &first);
    Require(program.checking_unit == &first && current_ast_arena &&
                current_ast_arena == first.module.arena.get(),
            "normal visit selected the wrong arena");
    struct Interrupted : std::exception {};
    try {
      const ScopedUnitVisit inner(program, &second, ensure_arena(edited).get());
      Require(program.checking_unit == &second &&
                  current_ast_arena == edited.arena.get() &&
                  !second.module.arena,
              "dirty visit allocated in the old body");
      throw Interrupted{};
    } catch (const Interrupted&) {
      Require(program.checking_unit == &first &&
                  current_ast_arena == first.module.arena.get(),
              "interrupted visit failed to restore the parent");
    }
  }
  Require(!program.checking_unit && current_ast_arena == initial,
          "visit escaped the check");
}
}  // namespace
}  // namespace Agni

int main() {
  try {
    Agni::TestOrders();
    Agni::TestNestedVisits();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
