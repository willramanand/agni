#ifndef AGNI_SRC_PLATFORM_INPUT_LIMITS_H_
#define AGNI_SRC_PLATFORM_INPUT_LIMITS_H_
#include <cstddef>
#include <string>

namespace crux {
// `ceiling`, or a lower decimal count from the test-only variable `name`;
// garbage, empty or larger values leave `ceiling`, so the override can only
// tighten a bound.
size_t ReadLoweredLimit(const char* name, size_t ceiling);
// Bound on project metadata: agni.toml, agni.lock and the compiler source plan.
// The lock and plan are written by `agni` and grow with the package count (~250
// B per package), so the bound sits far above any real graph and is checked on
// write too: Agni never writes what it would refuse.
constexpr size_t kMetadataSizeCeiling = size_t{256} * 1024 * 1024;
// kMetadataSizeCeiling, unless the test-only AGNI_INTERNAL_METADATA_LIMIT
// lowers it.
size_t MetadataSizeLimit();
// "the N-byte metadata limit", for diagnostics.
std::string MetadataSizeLimitText();

}  // namespace crux
#endif  // AGNI_SRC_PLATFORM_INPUT_LIMITS_H_
