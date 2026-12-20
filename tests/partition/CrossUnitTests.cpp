#include "partition/CrossUnit.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <unordered_set>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "partition/Partition.hpp"

namespace {
void CheckCopies() {
  Agni::Function f{};
  f.m_Body = Agni::MakeStmt();
  f.m_PublicSymbol = true;
  f.m_Span = {5, 197};
  Agni::Partition units;
  units.function_units.emplace(&f, 1);
  units.unit_buckets = {1, 1};
  units.unit_origins = {Agni::CopyOrigin::kRoot, Agni::CopyOrigin::kDependency};
  if (Agni::CopiedFrom(units, f)) {
    throw std::runtime_error("cross-unit disabled");
  }
  units.cross_unit_inline = true;
  if (Agni::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("dependency at threshold");
  }
  ++f.m_Span.m_End;
  if (Agni::CopiedFrom(units, f) || Agni::CopiedFrom(units, f, true, 0) != 1 ||
      Agni::CopiedFrom(units, f, true, 1)) {
    throw std::runtime_error("loop bonus outside direct call");
  }
  units.unit_origins[1] = Agni::CopyOrigin::kStandard;
  if (Agni::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("standard library threshold");
  }
  f.m_InlineHint = "noinline";
  if (Agni::CopiedFrom(units, f, true, 0)) {
    throw std::runtime_error("noinline ignored");
  }
  f.m_PublicSymbol = false;
  if (Agni::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("must copy private callee for linkage");
  }
  units.unit_buckets[1] = 2;
  if (Agni::CopiedFrom(units, f)) {
    throw std::runtime_error("bucketed unit exposes its functions");
  }
  f.m_Instance = true;
  if (Agni::CopiedFrom(units, f) != 1) {
    throw std::runtime_error("unowned instance needs a copy");
  }
  units.instances_owned = true;
  if (Agni::CopiedFrom(units, f)) {
    throw std::runtime_error("owned noinline instance has its own shard");
  }
}

void CheckLoopCalls() {
  Agni::Function f{};
  f.m_Body = Agni::MakeStmt();
  f.m_Body->m_Kind = Agni::Stmt::Kind::For;
  f.m_Body->m_Init = Agni::MakeStmt();
  f.m_Body->m_Init->m_Kind = Agni::Stmt::Kind::Expression;
  f.m_Body->m_Init->m_Expr = Agni::MakeExpr();
  f.m_Body->m_Init->m_Expr->m_Kind = Agni::Expr::Kind::Call;
  f.m_Body->m_Init->m_Expr->m_LinkName = "once";
  f.m_Body->m_Condition = Agni::MakeExpr();
  f.m_Body->m_Condition->m_Kind = Agni::Expr::Kind::Call;
  f.m_Body->m_Condition->m_LinkName = "repeat";
  Agni::Cgu cgu;
  cgu.fns.push_back({0, &f});
  if (Agni::CollectLoopCalled(cgu) !=
      std::unordered_set<std::string>{"repeat"}) {
    throw std::runtime_error("for-loop initialization executes once");
  }
  const auto hot = Agni::DecodeCrossUnitCallee("*repeat");
  const auto cold = Agni::DecodeCrossUnitCallee("once");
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
