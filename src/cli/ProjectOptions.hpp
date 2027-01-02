#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/LanguageMode.hpp"
#include "package/Error.hpp"

namespace Agni::Cli
{
struct ProjectRequest;

// Retained if an invalid flag interrupts parsing. Diagnostics must reflect the
// last format selected by the caller, even if no usable options were produced.
struct ProjectReportOptions
{
    std::string m_Command;
    bool m_Json = false;
    bool m_Locked = false;
    bool m_Offline = false;
    bool m_SuggestUsage = false;
};

struct ProjectBuildOptions
{
    std::filesystem::path m_Output, m_Timings, m_PanicAllowlist;
    std::vector<std::string> m_RequestedFeatures, m_DenyPanicFrom;
    std::vector<std::string> m_SharedDeps, m_NoSharedDeps;
    std::string m_Target, m_TargetSdk, m_Runner, m_Profile, m_OptLevel, m_Debug, m_Lto, m_Backend, m_Sanitize;
    std::string m_ErrorLimit, m_Jobs, m_BorrowScale, m_CacheDir, m_BuildDir, m_CopyTo;
    std::string m_PgoGenerate, m_PgoUse;
    std::vector<std::string> m_EmitKinds;
    std::filesystem::path m_EmitDir;
    bool m_EmitStdout = false;
    bool m_HotReload = false;
    bool m_Coverage = false;
    bool m_Release = false;
    bool m_TargetExplicit = false;
    bool m_NoDefaultFeatures = false;
    bool m_AllFeatures = false;
    // Disable the driver's own input-manifest no-op and forward to the compiler.
    bool m_NoIncremental = false;
    bool m_VerifyIncremental = false;
    bool m_ExplainCache = false;
    std::optional<bool> m_DaemonFlag, m_DevSharedDepsFlag;
    std::optional<LanguageMode> m_LanguageMode;
};

struct ProjectTestOptions
{
    std::string m_Jobs;
    std::string m_Shard;
    std::vector<std::string> m_Excludes, m_IncludeTags, m_ExcludeTags;
    std::size_t m_ShardIndex = 0; // 1-based when m_ShardCount > 0
    std::size_t m_ShardCount = 0;
    // Stop at the first failing unit test or tests/*.agni program.
    bool m_FailFast = false;
    // Opt out of bundling compatible test programs in a single executable.
    bool m_SeparateBins = false;
    bool m_List = false;
    bool m_Affected = false;
    bool m_ExplainAffected = false;
    std::filesystem::path m_ImpactReport;
    std::optional<std::string> m_Seed;
    std::optional<std::string> m_Cases;
    std::filesystem::path m_Replay;
    bool m_NoShrink = false;
    bool m_Failed = false;
    bool m_Watch = false;
    bool m_ProfileTests = false;
    bool m_NoCache = false;
    bool m_NoRun = false;
    bool m_Coverage = false;
    std::filesystem::path m_CoverageOut;
    std::string m_CoverageFormat;
};

struct ProjectBenchOptions
{
    std::filesystem::path m_Save, m_Ab;
    std::optional<double> m_MaxRatio;
    bool m_Dev = false;
};

struct ProjectCheckOptions
{
    bool m_InspectPolicy = false;
    bool m_LintCheck = false;
    bool m_DocCheck = false;
    bool m_CheckConventions = false;
    bool m_CheckTests = false;
    bool m_DenyWarnings = false;
    bool m_IncludeFixes = false;
};

struct ProjectFixOptions
{
    bool m_ApplyFlag = false;
    bool m_HasMigrate = false;
    std::string m_MigrateTarget;
    std::set<std::string> m_Codes;
    std::filesystem::path m_DiagnosticsJsonPath;
};

struct ProjectGitOptions
{
    std::string m_Url, m_Rev, m_Tag, m_Branch, m_Version, m_Subdir, m_Package;
    bool m_HasUrl = false;
    bool m_HasRev = false;
    bool m_HasTag = false;
    bool m_HasBranch = false;
    bool m_HasVersion = false;
    bool m_HasSubdir = false;
    bool m_HasPackage = false;
};

struct ProjectRegistryOptions
{
    std::string m_Selector, m_LoginToken, m_YankReason, m_OwnerAddLogin, m_OwnerRemoveLogin;
    bool m_HasLoginDevice = false;
    bool m_HasLoginToken = false;
    bool m_AllowDirty = false;
    bool m_YankUndo = false;
    bool m_OwnerList = false;
};

struct ProjectUpgradeOptions
{
    std::string m_Repo, m_ApiUrl, m_ExpectedSha256;
    bool m_Check = false;
    bool m_Force = false;
    bool m_HasRepo = false;
    bool m_HasApiUrl = false;
    bool m_HasExpectedSha256 = false;
};

struct ProjectOptions
{
    ProjectOptions() = default;
    [[nodiscard]]
    static auto Parse(const ProjectRequest& invocation, ProjectReportOptions& report)
        -> std::expected<ProjectOptions, Project::Error>;

    // Command-specific checks follow help, version and target resolution.
    [[nodiscard]]
    auto ValidateForCommand(const ProjectReportOptions& report) const -> std::expected<void, Project::Error>;

    std::filesystem::path m_Manifest, m_Path, m_DocOut, m_AccessDiff;
    std::vector<std::string> m_Positional, m_ProgramArguments;
    std::string m_ColorFlag, m_DiagnosticStyleFlag, m_ProgressFlag, m_PriorityFlag;
    std::optional<DiagnosticVersion> m_Diagnostics;
    bool m_ManifestExplicit = false;
    bool m_Library = false;
    bool m_Agents = false;
    bool m_OpenSite = false;
    bool m_Passthrough = false;
    bool m_DryRun = false;
    bool m_Quiet = false;
    bool m_Verbose = false;
    // bind-c --vendor commits generated outputs under vendor/c-import.
    bool m_Vendor = false;
    ProjectBuildOptions m_Build;
    ProjectTestOptions m_Test;
    ProjectBenchOptions m_Bench;
    ProjectCheckOptions m_Check;
    ProjectFixOptions m_Fix;
    ProjectGitOptions m_Git;
    ProjectRegistryOptions m_Registry;
    ProjectUpgradeOptions m_Upgrade;
};

} // namespace Agni::Cli
