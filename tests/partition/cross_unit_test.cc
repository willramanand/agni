#include "partition/cross_unit.h"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "partition/partition.h"

namespace {
void CheckCopies() {
  crux::Function f{};
  f.body = crux::make_stmt();
  f.public_symbol = true;
  f.span = {5, 197};
  crux::Partition units;
  units.function_units.emplace(&f, 1);
  units.unit_buckets = {1, 1};
  units.unit_origins = {crux::CopyOrigin::kRoot, crux::CopyOrigin::kDependency};
  if (crux::CopiedFrom(units, f)) {
    throw std::runtime_error("cross-unit disabled");
  }
  units.cross_unit_inline = true;
  if (crux::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("dependency at threshold");
  }
  ++f.span.end;
  if (crux::CopiedFrom(units, f) || crux::CopiedFrom(units, f, true, 0) != 1 ||
      crux::CopiedFrom(units, f, true, 1)) {
    throw std::runtime_error("loop bonus outside direct call");
  }
  units.unit_origins[1] = crux::CopyOrigin::kStandard;
  if (crux::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("standard library threshold");
  }
  f.inline_hint = "noinline";
  if (crux::CopiedFrom(units, f, true, 0)) {
    throw std::runtime_error("noinline ignored");
  }
  f.public_symbol = false;
  if (crux::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("must copy private callee for linkage");
  }
  units.unit_buckets[1] = 2;
  if (crux::CopiedFrom(units, f)) {
    throw std::runtime_error("bucketed unit exposes its functions");
  }
  f.instance = true;
  if (crux::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("unowned instance needs a copy");
  }
  units.instances_owned = true;
  if (crux::CopiedFrom(units, f)) {
    throw std::runtime_error("owned noinline instance has its own shard");
  }
}

void CheckLoopCalls() {
  crux::Function f{};
  f.body = crux::make_stmt();
  f.body->kind = crux::Stmt::For;
  f.body->init = crux::make_stmt();
  f.body->init->kind = crux::Stmt::Expression;
  f.body->init->expr = crux::make_expr();
  f.body->init->expr->kind = crux::Expr::Call;
  f.body->init->expr->link_name = "once";
  f.body->condition = crux::make_expr();
  f.body->condition->kind = crux::Expr::Call;
  f.body->condition->link_name = "repeat";
  crux::Cgu cgu;
  cgu.fns.push_back({0, &f});
  if (crux::CollectLoopCalled(cgu) !=
      std::unordered_set<std::string>{"repeat"}) {
    throw std::runtime_error("for-loop initialization executes once");
  }
  const auto hot = crux::DecodeCrossUnitCallee("*repeat");
  const auto cold = crux::DecodeCrossUnitCallee("once");
  if (hot.name != "repeat" || !hot.loop_hot || cold.name != "once" ||
      cold.loop_hot) {
    throw std::runtime_error("cache callee marker");
  }
}
}  // namespace

int main() try {
  CheckCopies();
  CheckLoopCalls();
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
