#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace Agni::Project
{
// The project graph does not inspect these immutable, per-package values.
struct ProjectInputs
{
    enum class Assets
    {
        Profile,
        Embed,
        External
    };
    std::filesystem::path m_Project, m_Models;
    std::string m_Module = "ui";
    Assets m_Assets = Assets::Profile;
};
inline constexpr std::string_view k_GeneratedTree = ".agni/veyl/";
} // namespace Agni::Project
