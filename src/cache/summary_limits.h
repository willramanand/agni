#ifndef AGNI_SRC_CACHE_SUMMARY_LIMITS_H_
#define AGNI_SRC_CACHE_SUMMARY_LIMITS_H_

#include <cstddef>
#include <cstdint>

namespace Agni {

// Read bounds (untrusted input). The file never exceeds
// SummarySizeBound(source bytes): every recorded unit and function is a unit
// / function of the program, so it is proportional to the program.
// Representation limits, not project caps.
constexpr size_t kSummaryUnitLimit = size_t{1} << 20;
constexpr size_t kSummaryFunctionLimit = size_t{1} << 24;  // per unit
constexpr size_t kSummaryParameterLimit = size_t{1} << 16;
constexpr size_t kSummaryNameLimit = size_t{1} << 16;
constexpr size_t SummarySizeBound(uint64_t source_bytes) {
  const uint64_t floor = uint64_t{16} << 20;
  const uint64_t scaled = source_bytes > (uint64_t{1} << 40)
                              ? (uint64_t{1} << 42)
                              : 4 * source_bytes + floor;
  return static_cast<size_t>(scaled);
}

// A recorded body span must fit 32 bits (a larger source file just records no
// spans).
constexpr uint64_t kSummaryOffsetLimit = UINT32_MAX;
// The size sidecar's own read bound (one short line).
constexpr size_t kSummarySizeFileBound = 256;

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_SUMMARY_LIMITS_H_
