#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "model/LanguageMode.hpp"

namespace Agni::Query
{

struct ModeSelection
{
    LanguageMode m_Mode = LanguageMode::Beta2026;
    std::string m_ModeName = "2026";
    std::string m_Source = "default";
    std::string m_Target;
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Error;
};

// Read-only resolution of effective language mode, target, and optional manifest path.
[[nodiscard]]
auto ResolveModeAndTarget(std::optional<std::string_view> cliLanguage, std::optional<std::string_view> cliTarget,
                          std::optional<std::string_view> cliManifestPath) -> ModeSelection;

} // namespace Agni::Query
