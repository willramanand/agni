#include "cache/stdlib_eligibility.h"

#include <cstddef>
#include <iostream>
#include <memory>

#include "codegen/cgu.hpp"
#include "model/program.h"
#include "model/unit.h"

namespace {
bool EligibleUnits() {
  crux::Program program;
  for (int i = 0; i < 4; ++i)
    program.units.push_back(std::make_unique<crux::Unit>());
  // The root cannot be shared even if it carries the shipped flag.
  program.units[0]->shipped_std = true;
  program.units[1]->shipped_std = true;
  program.units[2]->shipped_std = true;
  crux::Partition partition;
  auto& cgu = partition.cgus.emplace_back();
  auto eligible = [&] {
    return crux::is_std_cache_eligible(program, partition, 0);
  };
  if (eligible() || crux::is_std_cache_eligible(program, partition, 1))
    return false;
  cgu.unit = 1;
  if (!eligible()) return false;
  cgu.entry = true;
  if (eligible()) return false;
  cgu.entry = false;
  cgu.whole_program = true;
  if (eligible()) return false;
  cgu.whole_program = false;
  cgu.instances = true;
  if (eligible()) return false;
  cgu.std_instances = true;
  cgu.providers = {2};
  cgu.generic_providers = {{2, nullptr}};
  cgu.fns = {{2, nullptr}};
  if (!eligible()) return false;
  // Reject the entry unit, a project source and an out-of-bounds index at
  // each point where an otherwise shareable shard can depend on another unit.
  for (size_t bad : {0U, 3U, 4U}) {
    cgu.unit = bad;
    if (eligible()) return false;
    cgu.unit = 1;
    cgu.providers.front() = bad;
    if (eligible()) return false;
    cgu.providers.front() = 2;
    cgu.generic_providers.front().first = bad;
    if (eligible()) return false;
    cgu.generic_providers.front().first = 2;
    cgu.fns.front().unit = bad;
    if (eligible()) return false;
    cgu.fns.front().unit = 2;
  }
  return eligible();
}
}  // namespace

int main() {
  if (EligibleUnits()) return 0;
  std::cerr << "stdlib cache eligibility changed\n";
  return 1;
}
