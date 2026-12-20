#include "platform/input_limits.h"

#include <algorithm>
#include <cstddef>
#include <string>

#include "platform/environment.h"

namespace crux {
size_t ReadLoweredLimit(const char* name, size_t ceiling) {
  const auto raw = EnvironmentValue(name);
  if (!raw || raw->empty()) {
    return ceiling;
  }
  size_t value = 0;
  for (char c : *raw) {
    if (c < '0' || c > '9' || value > ceiling / 10) {
      return ceiling;
    }
    value = value * 10 + static_cast<size_t>(c - '0');
  }
  return std::min(value, ceiling);
}
size_t MetadataSizeLimit() {
  static const size_t kLimit =
      ReadLoweredLimit("AGNI_INTERNAL_METADATA_LIMIT", kMetadataSizeCeiling);
  return kLimit;
}
std::string MetadataSizeLimitText() {
  return "the " + std::to_string(MetadataSizeLimit()) + "-byte metadata limit";
}

}  // namespace crux
