#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "cli/ProjectOptions.hpp"
#include "DiagnosticRender.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Subprocess.hpp"
#include "RegistrySource.hpp"
#include "Target.hpp"
#include "Upgrade.hpp"

namespace Agni::Cli
{
struct ProjectPhase
{
    std::string m_Name;
    double m_Milliseconds;
    std::optional<bool> m_CacheHit;
};
// Each compilation owns its result. Parallel test workers merge these on
// the driver thread in input order.
struct CompileResult
{
    std::optional<Agni::ProcessOutput> m_Compiler;
    std::optional<Agni::ProcessOutput> m_Program;
    std::vector<ProjectPhase> m_Phases;
    std::vector<std::string> m_CopiedArtifacts;
    int m_ExitCode = 0;
};

auto ElapsedMilliseconds(std::chrono::steady_clock::time_point start) -> double;

struct TestResult
{
    std::string m_Path;
    int m_ExitCode;
    std::string m_CompilerJson, m_Out, m_Err;
    bool m_OutputTruncated = false;
};
// L3 (D639): one `test "name" { }` declaration's outcome.
struct UnitTestResult
{
    std::string m_Module, m_Name, m_ExpectedPanic, m_Status, m_Out, m_Err, m_Message;
    bool m_Serial = false;
    std::vector<std::string> m_Tags;
};
// VG (G1b): one `bench "name" (b: &mut test::Bencher) { }` measurement.
struct BenchCaseResult
{
    std::string m_Module, m_Name;
    std::size_t m_Samples = 0;
    std::uint64_t m_ItersPerSample = 0;
    double m_MedianNs = 0, m_P95Ns = 0, m_MinNs = 0, m_MadNs = 0, m_CpuWallRatio = 1.0;
    std::optional<double> m_MbPerSec, m_RatioMedian, m_RatioMin, m_RatioMax;
};
struct DeferredMigrationItem
{
    std::string m_File;
    std::size_t m_Line = 0;
    std::size_t m_Column = 0;
    std::string m_Code;
    std::string m_Rule;
    std::string m_MigrationId;
    std::string m_Guide;
    std::string m_Message;
};
struct MigrationSummary
{
    bool m_Active = false;
    std::string m_MigrateTarget;
    bool m_DryRun = true;
    bool m_VerifiedEmptySecondDiff = false;
    std::size_t m_FilesChanged = 0;
    std::size_t m_EditsApplied = 0;
    std::string m_UnifiedDiff;
    std::vector<DeferredMigrationItem> m_Deferred;
};
struct ProjectReport : ProjectReportOptions
{
    bool m_Color = false, m_Quiet = false;
    std::optional<Agni::DiagnosticStyle> m_Style;
    const Agni::TargetDescription* m_Target = &Agni::HostTarget();
    std::filesystem::path m_TargetSdkSysroot;
    std::vector<ProjectPhase> m_Phases;
    std::optional<Project::Graph> m_Graph;
    std::optional<Agni::ProcessOutput> m_Compiler, m_Program;
    std::vector<TestResult> m_Tests;
    std::vector<UnitTestResult> m_UnitTests;
    std::size_t m_UnitFiltered = 0;
    bool m_UnitRan = false;
    std::vector<BenchCaseResult> m_BenchCases;
    bool m_BenchRan = false;
    std::vector<std::string> m_CopiedArtifacts;
    MigrationSummary m_Migration;
    std::optional<Project::PublishSummary> m_PublishSummary;
    std::optional<Project::UpgradeResult> m_UpgradeResult;
    std::vector<std::pair<std::string, std::string>> m_OwnersList;
    bool m_OwnersListed = false;
    bool m_IncludeFixes = false;

    void Emit(int code, const std::string& diagnostic = {}, const std::string& message = {}) const;
};
} // namespace Agni::Cli
