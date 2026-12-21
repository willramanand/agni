#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace Agni
{

// Source-language grammar and semantic mode (§13.2).
// Distinguishes historical pre-freeze source (`legacy` / `0.9`) from the
// Edition 3 semi-frozen beta source contract (`2026`).
enum class LanguageMode : uint8_t
{
    Legacy = 0,
    Beta2026 = 1,
};

// Default language mode after Edition 3 Beta2026 cutover; legacy sources remain
// supported via `--language=legacy` or `[package] language = "legacy"`.
inline constexpr LanguageMode k_DefaultLanguageMode = LanguageMode::Beta2026;

[[nodiscard]]
inline constexpr auto LanguageModeName(LanguageMode mode) noexcept -> std::string_view
{
    switch (mode)
    {
    case LanguageMode::Legacy:
        return "legacy";
    case LanguageMode::Beta2026:
        return "2026";
    }
    return "legacy";
}

[[nodiscard]]
inline constexpr auto ParseLanguageMode(std::string_view text) noexcept -> std::optional<LanguageMode>
{
    if (text == "legacy" || text == "0.9")
    {
        return LanguageMode::Legacy;
    }
    if (text == "2026" || text == "beta2026")
    {
        return LanguageMode::Beta2026;
    }
    return std::nullopt;
}

} // namespace Agni
