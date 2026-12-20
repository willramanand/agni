#include "partition/memo_template.h"

#include <cstdio>
#include <exception>
#include <stdexcept>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/instance_counters.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/reflection.h"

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
  f.body = Agni::make_stmt();
  f.body->kind = Agni::Stmt::Expression;
  f.body->expr = Agni::make_expr();
  f.body->expr->kind = Agni::Expr::Boolean;
  f.body->expr->symbol = 16;
  f.result = Agni::Type::result(Agni::Type{"i32"}, Agni::Type{"u8"});
  f.body->expr->type = f.result;
  const auto replay = analyze();
  if (!replay.parallel || replay.next_sym != 17 ||
      replay.param_types.size() != 1 ||
      replay.param_types.front().type != &f.result) {
    throw std::runtime_error("symbol allocation or first-use type warming");
  }
  f.body->expr->link_name = Agni::deferred_static_assert_mark;
  if (analyze().parallel) {
    throw std::runtime_error("deferred assertion accepted by worker");
  }
  f.body->expr->link_name = "";
  f.body->otherwise = Agni::make_stmt();
  f.body->otherwise->kind = Agni::Stmt::ConstFor;
  if (analyze().parallel) {
    throw std::runtime_error("nested constant loop accepted by worker");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
