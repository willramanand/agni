#include "cache/stdlib_eligibility.h"

#include <cstddef>

#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/partition.h"

namespace Agni {

bool IsStdCacheEligible(const Program& program, const Partition& cgus,
                        size_t index) {
  if (index >= cgus.cgus.size()) {
    return false;
  }
  const auto& cgu = cgus.cgus[index];
  if (cgu.whole_program || cgu.entry || cgu.unit == 0 ||
      cgu.unit >= program.units.size()) {
    return false;
  }
  if (cgu.instances && !cgu.std_instances) {
    return false;
  }
  if (!program.units[cgu.unit]->shipped_std) {
    return false;
  }
  for (const size_t provider : cgu.providers) {
    if (provider == 0 || provider >= program.units.size() ||
        !program.units[provider]->shipped_std) {
      return false;
    }
  }
  if (cgu.std_instances) {
    for (const auto& [u, _] : cgu.generic_providers) {
      if (u == 0 || u >= program.units.size() ||
          !program.units[u]->shipped_std) {
        return false;
      }
    }
    for (const auto& fn : cgu.fns) {
      if (fn.unit == 0 || fn.unit >= program.units.size() ||
          !program.units[fn.unit]->shipped_std) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace Agni
