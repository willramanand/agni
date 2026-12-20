#include "sema/body/worker_outcome.h"

#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "checked_module.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
namespace Agni {
namespace {
using testing::Require;
void TestDraft() {
  std::unique_ptr<Function> draft;
  auto shared = std::make_shared<Stmt::ConstForInfo>();
  shared->parent_variant_symbol = 103;
  {
    AstArena arena;
    const AstArenaScope scope(&arena);
    Function original;
    original.name = "sample";
    original.link_name = "test.sample";
    original.parameters.emplace_back().symbol = 100;
    original.generics.emplace_back().requires_value =
        std::make_shared<ValueRequirement>();
    original.partial_moves.push_back({101, {1}});
    original.body = make_stmt();
    auto& st = *original.body;
    st.kind = Stmt::ConstFor;
    st.symbol = 102;
    st.const_for = shared;
    st.expr = make_expr();
    st.expr->kind = Expr::Match;
    st.expr->symbol = 100;
    auto& arm = *st.expr->arms.emplace_back(make_match_arm());
    arm.symbols = {99, 100, 103, 104};
    arm.guard = make_expr();
    arm.guard->kind = Expr::Name;
    arm.guard->symbol = 102;
    arm.expr = make_expr();
    arm.expr->kind = Expr::Temporary;
    arm.expr->symbol = 103;
    arm.body = make_stmt();
    arm.body->kind = Stmt::Expression;
    arm.body->expr = make_expr();
    arm.body->expr->kind = Expr::PlaceValue;
    arm.body->expr->symbol = 101;
    draft = CloneFunctionForBody(original);
    Require(st.expr.is_arena() && !draft->body.is_arena() &&
                !draft->body->expr.is_arena() &&
                !draft->body->expr->arms[0].is_arena(),
            "worker draft retained arena ownership");
    Require(draft->body->const_for == shared && draft->name == original.name &&
                draft->link_name == original.link_name,
            "draft metadata changed");
    draft->body->symbol = 101;
    Require(st.symbol == 102, "worker mutated original body");
  }
  Function final_fn;
  final_fn.generics.emplace_back().requires_value = nullptr;
  int next_id = 7;
  CommitFunctionDraft(final_fn, *draft, 100, 104, next_id);
  const auto& st = *final_fn.body;
  const auto& arm = *st.expr->arms[0];
  Require(!draft->body && next_id == 11 && final_fn.generics[0].requires_value,
          "wrong transfer or reserved symbol count");
  Require(st.symbol == 8 && st.expr->symbol == 100 &&
              final_fn.parameters[0].symbol == 7 &&
              final_fn.partial_moves[0].first == 8,
          "wrong declaration or expression remap");
  Require(arm.symbols == std::vector<int>{99, 7, 10, 104} &&
              arm.guard->symbol == 9 && arm.expr->symbol == 10 &&
              arm.body->expr->symbol == 8,
          "worker symbol range changed");
  Require(st.const_for->parent_variant_symbol == 10 &&
              shared->parent_variant_symbol == 103,
          "remap modified shared metadata");
  Function retry;
  retry.parameters.emplace_back().symbol = 100;
  next_id = INT32_MAX - 1;
  CommitFunctionDraft(final_fn, retry, 100, 104, next_id);
  Require(next_id == INT32_MAX - 1 && final_fn.parameters[0].symbol == 100,
          "symbol overflow changed IDs");
}
void TestState() {
  Program program;
  Unit unit{};
  WorkerOutcome worker;
  Structure structure{};
  Enumeration enumeration{};
  worker.touched_non_root_structs = {nullptr, &structure};
  worker.touched_non_root_enums = {&enumeration, nullptr};
  worker.delta_alias_result_positions = 3;
  worker.delta_root_result_positions = 4;
  worker.delta_std_result_positions = 5;
  worker.reclaim_failed = true;
  worker.snapshot_reclaim_failed = true;
  worker.has_const_for = true;
  unit.package_result_positions = SIZE_MAX - 1;
  program.root_result_positions = SIZE_MAX - 1;
  ApplyWorkerState(program, unit, worker);
  Require(program.alias_result_positions == 3 &&
              program.std_result_positions == 5 &&
              program.root_result_positions == SIZE_MAX &&
              unit.package_result_positions == SIZE_MAX,
          "result counters did not saturate");
  Require(program.reclaim_failed && program.snapshot_reclaim_failed &&
              program.has_const_for && structure.non_root_used &&
              enumeration.non_root_used,
          "lost deferred worker state");
  unit.shipped_std = true;
  unit.package_result_positions = 0;
  ApplyWorkerState(program, unit, worker);
  Require(unit.package_result_positions == 0,
          "standard unit charged a package");
  VoidCall site{};
  site.callbacks.push_back({4, {}, nullptr});
  Require(site.CallbackFor(4) == &site.callbacks[0] && !site.CallbackFor(5),
          "lost callback");
  site.callbacks.push_back({4, {}, nullptr});
  Require(!site.CallbackFor(4), "ambiguous callback picked an owner");
}
}  // namespace
}  // namespace Agni
int main() {
  try {
    Agni::TestDraft();
    Agni::TestState();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
