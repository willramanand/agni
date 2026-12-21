#pragma once

#include <expected>
#include <filesystem>
#include <string>

#include "package/Error.hpp"

namespace Agni::Cli
{
struct ProjectReport;
[[nodiscard]]
auto RunCleanCommand(const std::filesystem::path& manifest, const std::string& cliBuildDir, const ProjectReport& report)
    -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
