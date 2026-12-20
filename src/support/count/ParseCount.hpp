#pragma once

#include <cstddef>
#include <optional>
#include <string_view>

namespace Agni {

// Decimal count without sign or separators; nullopt when malformed or above
// SIZE_MAX.
[[nodiscard]]
auto ParseCount(std::string_view text) noexcept -> std::optional<std::size_t>;

}  // namespace Agni
