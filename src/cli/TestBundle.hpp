#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectBuild;
struct ProjectReport;
class TestPackage;

struct TestBundle
{
    // One slot per input in original order. An empty entry compiles separately.
    std::vector<std::optional<std::size_t>> m_Slots;
    std::filesystem::path m_Executable;
};

// Only publish slots after compiling the dispatcher successfully.
[[nodiscard]]
auto BuildTestBundle(const ProjectBuild& build, const TestPackage& tests, const Project::FeatureSets& features,
                     const std::filesystem::path& testsDir, std::span<const std::filesystem::path> files,
                     ProjectReport& report) -> std::expected<TestBundle, Project::Error>;
} // namespace Agni::Cli
