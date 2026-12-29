#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace Agni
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

// The source spelling (`C`, `sysv64`, ..), and back (nullopt for an unknown name).
[[nodiscard]]
auto AbiName(Abi abi) noexcept -> const char*;
[[nodiscard]]
auto ParseAbi(std::string_view name) noexcept -> std::optional<Abi>;
} // namespace Agni
