#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
struct FileExporter;

// Per-request target and SDK selection extracted across the daemon boundary.
// No process-global mutable target state is retained between requests.
struct DaemonTargetSelection
{
    std::string m_Target;
    std::string m_TargetSdk;
    std::string m_AndroidNdk;
    int m_AndroidApi = 0;
    bool m_AndroidApiExplicit = false;
    bool m_SdkFromCli = false;
    bool m_NdkFromCli = false;
    std::string m_Error;
};

auto ExtractDaemonTargetSelection(const std::vector<std::string>& argv,
                                  const std::vector<std::pair<std::string, std::string>>& env) -> DaemonTargetSelection;
// Returns "" when valid, or an error message if protocol build ID or target SDK disagrees.
auto ValidateDaemonTargetSelection(const DaemonTargetSelection& selection, std::string_view expectedBuildId,
                                   std::string_view requestBuildId) -> std::string;

// Serve requests synchronously. Each request owns its captured output until
// all compiler state has been restored.
auto RunDaemonServer(int argc, char* const* argv, const FileExporter& exporter) -> int;
} // namespace Agni
