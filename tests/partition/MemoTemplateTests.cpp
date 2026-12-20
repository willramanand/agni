#include "partition/MemoTemplate.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/InstanceCounters.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/Reflection.hpp"

int main() try {
  Agni::Program program;
  Agni::Partition partition;
  Agni::Instantiator inst(program, partition, Agni::InstanceCounters{},
                          Agni::Instantiator::Mode::kReplay);
  Agni::Function f{};
  const auto analyze = [&] { return Agni::AnalyzeMemoTemplate(inst, f); };
  if (analyze().parallel) {
    throw std::runtime_error("declaration scheduled for parallel replay");
  }
  f.m_Body = Agni::MakeStmt();
  f.m_Body->m_Kind = Agni::Stmt::Kind::Expression;
  f.m_Body->m_Expr = Agni::MakeExpr();
  f.m_Body->m_Expr->m_Kind = Agni::Expr::Kind::Boolean;
  f.m_Body->m_Expr->m_Symbol = 16;
  f.m_Result = Agni::Type::Result(Agni::Type{"i32"}, Agni::Type{"u8"});
  f.m_Body->m_Expr->m_Type = f.m_Result;
  const auto replay = analyze();
  if (!replay.parallel || replay.next_sym != 17 ||
      replay.param_types.size() != 1 ||
      replay.param_types.front().type != &f.m_Result) {
    throw std::runtime_error("symbol allocation or first-use type warming");
  }
  f.m_Body->m_Expr->m_LinkName = Agni::k_DeferredStaticAssertMark;
  if (analyze().parallel) {
    throw std::runtime_error("deferred assertion accepted by worker");
  }
  f.m_Body->m_Expr->m_LinkName = "";
  f.m_Body->m_Otherwise = Agni::MakeStmt();
  f.m_Body->m_Otherwise->m_Kind = Agni::Stmt::Kind::ConstFor;
  if (analyze().parallel) {
    throw std::runtime_error("nested constant loop accepted by worker");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
