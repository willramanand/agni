#include "driver/CguArtifacts.hpp"

#include <cstddef>
#include <cstdio>

namespace {
bool CheckColumns(std::size_t count, bool copying) {
  const Agni::CguArtifacts artifacts(count, copying);
  if (artifacts.digests.size() != count || artifacts.sizes.size() != count ||
      artifacts.objects.size() != count || artifacts.reused.size() != count ||
      artifacts.std_reused.size() != count ||
      artifacts.callees.size() != (copying ? count : 0)) {
    return false;
  }
  for (std::size_t i = 0; i < count; ++i) {
    if (artifacts.reused[i] || artifacts.std_reused[i] ||
        (copying && artifacts.callees[i].has_value())) {
      return false;
    }
  }
  return true;
}
}  // namespace

int main() {
  for (std::size_t count = 0; count < 4; ++count) {
    if (!CheckColumns(count, false) || !CheckColumns(count, true)) {
      std::fprintf(stderr, "incorrect artifact columns for %zu units\n", count);
      return 1;
    }
  }
  return 0;
}
