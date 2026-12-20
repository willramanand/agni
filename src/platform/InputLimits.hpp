#pragma once
#include <cstddef>
#include <string>

namespace Agni
{
// `ceiling`, or a lower decimal count from the test-only variable `name`;
// garbage, empty or larger values leave `ceiling`, so the override can only
// tighten a bound.
auto ReadLoweredLimit(const char* name, size_t ceiling) -> size_t;
// Bound on project metadata: agni.toml, agni.lock and the compiler source plan.
// The lock and plan are written by `agni` and grow with the package count (~250
// B per package), so the bound sits far above any real graph and is checked on
// write too: Agni never writes what it would refuse.
constexpr size_t k_MetadataSizeCeiling = size_t{256} * 1024 * 1024;
// kMetadataSizeCeiling, unless the test-only AGNI_INTERNAL_METADATA_LIMIT
// lowers it.
auto MetadataSizeLimit() -> size_t;
// "the N-byte metadata limit", for diagnostics.
auto MetadataSizeLimitText() -> std::string;

} // namespace Agni
