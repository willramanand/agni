#include "platform/InputLimits.hpp"

#include <cstddef>
#include <string>

#include "platform/Environment.hpp"

namespace Agni {
size_t ReadLoweredLimit(const char* name, size_t ceiling) {
  const auto raw = TryEnvironmentValue(name);
  if (!raw || !*raw || (*raw)->empty()) {
    return ceiling;
  }
  size_t value = 0;
  for (char c : **raw) {
    if (c < '0' || c > '9') {
      return ceiling;
    }
    const auto digit = static_cast<size_t>(c - '0');
    if (value > ceiling / 10 ||
        (value == ceiling / 10 && digit > ceiling % 10)) {
      return ceiling;
    }
    value = value * 10 + digit;
  }
  return value;
}
size_t MetadataSizeLimit() {
  static const size_t kLimit =
      ReadLoweredLimit("AGNI_INTERNAL_METADATA_LIMIT", kMetadataSizeCeiling);
  return kLimit;
}
std::string MetadataSizeLimitText() {
  return "the " + std::to_string(MetadataSizeLimit()) + "-byte metadata limit";
}

}  // namespace Agni
