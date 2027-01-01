#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>

#include "package/Error.hpp"
#include "package/Features.hpp"

namespace Agni::Cli
{
struct ProjectReport;
struct ProjectBuild;

struct WatchDebouncer
{
    using Clock = std::chrono::steady_clock;

    int64_t m_QuietMs = 75;
    int64_t m_MaxBurstMs = 500;
    bool m_Dirty = false;
    Clock::time_point m_BurstStart{};
    Clock::time_point m_LastChange{};

    auto Update(bool hasChange, Clock::time_point now) -> bool
    {
        if (hasChange)
        {
            if (!m_Dirty)
            {
                m_Dirty = true;
                m_BurstStart = now;
            }
            m_LastChange = now;
        }
        if (!m_Dirty)
        {
            return false;
        }
        const auto k_QuietMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_LastChange).count();
        const auto k_BurstMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_BurstStart).count();
        if (k_QuietMs >= m_QuietMs || k_BurstMs >= m_MaxBurstMs)
        {
            m_Dirty = false;
            return true;
        }
        return false;
    }
};

[[nodiscard]]
auto RunTestCommand(ProjectReport& report, const ProjectBuild& projectBuild, const Project::FeatureSets& featureSets,
                    const std::string& testFilter) -> std::expected<int, Project::Error>;
} // namespace Agni::Cli
