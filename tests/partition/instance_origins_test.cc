#include "partition/instance_origins.h"

#include <cstddef>
#include <cstdio>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/instance_counters.h"
#include "partition/instantiator.h"
#include "partition/partition.h"

namespace {
void AddCall(Agni::Function& f, const char* callee) {
  f.body = Agni::make_stmt();
  f.body->kind = Agni::Stmt::Expression;
  f.body->type = Agni::Type{"void"};
  f.body->expr = Agni::make_expr();
  f.body->expr->kind = Agni::Expr::Call;
  f.body->expr->type = Agni::Type{"void"};
  f.body->expr->link_name = callee;
}
}  // namespace

int main() try {
  Agni::Program program;
  program.units.emplace_back(std::make_unique<Agni::Unit>());
  program.units.emplace_back(std::make_unique<Agni::Unit>());
  program.units[1]->shipped_std = true;
  Agni::Partition partition;
  Agni::Function generic{};
  Agni::Instantiator inst(program, partition, Agni::InstanceCounters{});
  constexpr size_t kCount = 8;
  for (size_t i = 0; i < kCount; ++i) {
    auto& f =
        *partition.instances.emplace_back(std::make_unique<Agni::Function>());
    f.link_name = "fn" + std::to_string(i);
    f.result = Agni::Type{"i32"};
    partition.instance_units.push_back(i == 4 ? 0 : 1);
    inst.templates_.push_back(&generic);
  }
  inst.callees_.resize(kCount);
  inst.callee_units_.resize(kCount);
  inst.args_of_.resize(kCount);
  // A standard-library cycle remains shareable until a member reaches
  // user code. Body references can contribute edges independently of the
  // generic instance graph.
  inst.callees_[0] = {1};
  inst.callees_[1] = {2};
  inst.callees_[2] = {0};
  inst.callees_[3] = {0};
  AddCall(*partition.instances[5], "fn3");
  AddCall(*partition.instances[6], "unresolved");
  const auto classify = [&] {
    return Agni::ClassifyStandardInstances(program, inst, partition);
  };
  if (classify() !=
      std::vector<bool>{true, true, true, true, false, true, false, true}) {
    throw std::runtime_error("cycle, root unit or unknown external");
  }
  inst.callee_units_[2].insert(0);
  if (classify() != std::vector<bool>{false, false, false, false, false, false,
                                      false, true}) {
    throw std::runtime_error(
        "transitive user dependency crossed a shared shard");
  }
  inst.callee_units_[2].clear();
  inst.args_of_[2].push_back(Agni::Type{"unknown_user_type"});
  if (classify()[0]) {
    throw std::runtime_error("unknown nominal argument classified as standard");
  }
  inst.args_of_[2].clear();
  AddCall(*partition.instances[6], "crux_rt_probe");
  if (!classify()[6]) {
    throw std::runtime_error("runtime symbol rejected");
  }
  auto& cast = *partition.instances[6]->body->expr;
  cast.kind = Agni::Expr::Cast;
  cast.cast_type = Agni::Type{"i32"};
  cast.link_name = "crux_vt$example";
  cast.field_names = {"", "fn3"};
  if (!classify()[6]) {
    throw std::runtime_error("resolved standard vtable slot rejected");
  }
  cast.field_names = {"fn4"};
  if (classify()[6]) {
    throw std::runtime_error("user vtable slot classified as standard");
  }
  cast.field_names = {"crux_rt_probe"};
  if (classify()[6]) {
    throw std::runtime_error("runtime symbol accepted as a vtable slot");
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "%s\n", e.what());
  return 1;
}
