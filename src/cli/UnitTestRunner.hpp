#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectBuild;
struct ProjectReport;
struct UnitTestResult;
struct ExecutionPlan;

struct UnitTestSelectionContext
{
    const std::set<std::string>* m_AllowedUnitIds = nullptr;
    std::vector<std::string>* m_AllDiscoveredIds = nullptr;
    bool* m_DiscoveryComplete = nullptr;
    std::vector<UnitTestResult>* m_ListedUnits = nullptr;
    const ExecutionPlan* m_ExecutionPlan = nullptr;
    bool m_NoRun = false;
    std::filesystem::path* m_BuiltBinary = nullptr;
    std::vector<uint64_t>* m_UnitDurationsMs = nullptr;
    std::vector<std::string>* m_BatchFailures = nullptr;
    std::optional<std::string> m_ProfileFilePattern;
};

[[nodiscard]]
auto RunUnitTests(ProjectReport& report, const ProjectBuild& build, const Project::FeatureSets& features,
                  const std::string& filter, std::size_t testWorkers,
                  const UnitTestSelectionContext* selection = nullptr) -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
