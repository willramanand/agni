#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Cli
{
struct CompileResult;

// The caller keeps all source-plan and test-list files alive through Execute.
struct CompilerCommand
{
    std::vector<std::string> m_Arguments;
    const std::filesystem::path& m_Destination;
    bool m_Checking;
    bool m_Timings;
    bool m_NoopMissed;
    bool m_CheckCacheMissed = false;
    std::string m_NoopExplain;
    bool m_SuppressTtyProgress;
    std::uint32_t m_DaemonPoolSlot;
    std::optional<std::filesystem::path> m_TimingsFile = std::nullopt;
};

// Shared by the parallel project test workers. Each call revalidates the
// selected compiler and owns its output and environment.
struct CompilerTransport
{
    const std::filesystem::path& m_Compiler;
    std::chrono::steady_clock::time_point m_Started;
    const std::vector<std::pair<std::string, std::string>>& m_ProgressEnvironment;
    const std::vector<std::pair<std::string, std::string>>& m_DiagEnvironment;
    std::optional<bool> m_DaemonFlag;
    bool m_Verbose = false;
    bool m_ExplainCache = false;
    std::mutex& m_VerboseMu;

    [[nodiscard]]
    auto Execute(CompilerCommand request, CompileResult& out) const -> std::expected<void, Project::Error>;
};
} // namespace Agni::Cli
