#include "partition/memo_template.h"

#include <cstdio>
#include <exception>
#include <stdexcept>

#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "partition/instance_counters.h"
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/reflection.h"

int main() try {
  crux::Program program;
  crux::Partition partition;
  crux::Instantiator inst(program, partition, crux::InstanceCounters{},
                          crux::Instantiator::Mode::kReplay);
  crux::Function f{};
  const auto analyze = [&] { return crux::AnalyzeMemoTemplate(inst, f); };
  if (analyze().parallel) {
    throw std::runtime_error("declaration scheduled for parallel replay");
  }
  f.body = crux::make_stmt();
  f.body->kind = crux::Stmt::Expression;
  f.body->expr = crux::make_expr();
  f.body->expr->kind = crux::Expr::Boolean;
  f.body->expr->symbol = 16;
  f.result = crux::Type::result(crux::Type{"i32"}, crux::Type{"u8"});
  f.body->expr->type = f.result;
  const auto replay = analyze();
  if (!replay.parallel || replay.next_sym != 17 ||
      replay.param_types.size() != 1 ||
      replay.param_types.front().type != &f.result) {
    throw std::runtime_error("symbol allocation or first-use type warming");
  }
  f.body->expr->link_name = crux::deferred_static_assert_mark;
  if (analyze().parallel) {
    throw std::runtime_error("deferred assertion accepted by worker");
  }
  f.body->expr->link_name = "";
  f.body->otherwise = crux::make_stmt();
  f.body->otherwise->kind = crux::Stmt::ConstFor;
  if (analyze().parallel) {
    throw std::runtime_error("nested constant loop accepted by worker");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
