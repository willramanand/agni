#pragma once

#include <cstddef>
#include <cstdint>

namespace Agni
{

// Read bounds (untrusted input). The file never exceeds
// SummarySizeBound(source bytes): every recorded unit and function is a unit
// / function of the program, so it is proportional to the program.
// Representation limits, not project caps.
constexpr size_t k_SummaryUnitLimit = size_t{1} << 20U;
constexpr size_t k_SummaryFunctionLimit = size_t{1} << 24U; // per unit
constexpr size_t k_SummaryParameterLimit = size_t{1} << 16U;
constexpr size_t k_SummaryNameLimit = size_t{1} << 16U;
constexpr auto SummarySizeBound(uint64_t sourceBytes) -> size_t
{
    const uint64_t k_Floor = uint64_t{16} << 20U;
    const uint64_t k_Scaled = sourceBytes > (uint64_t{1} << 40U) ? (uint64_t{1} << 42U) : 4 * sourceBytes + k_Floor;
    return static_cast<size_t>(k_Scaled);
}

// A recorded body span must fit 32 bits (a larger source file just records no
// spans).
constexpr uint64_t k_SummaryOffsetLimit = UINT32_MAX;
// The size sidecar's own read bound (one short line).
constexpr size_t k_SummarySizeFileBound = 256;

} // namespace Agni
