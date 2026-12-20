#include "cache/stdlib_eligibility.h"

#include <cstddef>
#include <iostream>
#include <memory>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Partition.hpp"

namespace {
bool EligibleUnits() {
  Agni::Program program;
  for (int i = 0; i < 4; ++i)
    program.m_Units.push_back(std::make_unique<Agni::Unit>());
  // The root cannot be shared even if it carries the shipped flag.
  program.m_Units[0]->m_ShippedStd = true;
  program.m_Units[1]->m_ShippedStd = true;
  program.m_Units[2]->m_ShippedStd = true;
  Agni::Partition partition;
  auto& cgu = partition.cgus.emplace_back();
  auto eligible = [&] {
    return Agni::IsStdCacheEligible(program, partition, 0);
  };
  if (eligible() || Agni::IsStdCacheEligible(program, partition, 1))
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
