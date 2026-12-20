#pragma once

#include <cstdint>

namespace crux
{
// Stored by the model and the syntax codec. Preserve the byte values even when
// the target-specific mapping to native calling conventions changes.
enum class Abi : std::uint8_t
{
    C = 0,
    SysV64 = 1,
    Win64 = 2,
    EfiApi = 3,
    VectorCall = 4
};
} // namespace crux
