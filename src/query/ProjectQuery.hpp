#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "model/LanguageMode.hpp"
#include "package/PackageGraph.hpp"
#include "query/QueryTypes.hpp"
#include "query/SymbolModel.hpp"

namespace Agni
{
struct TargetDescription;
} // namespace Agni

namespace Agni::Query
{

struct ProjectQueryOptions
{
    std::optional<std::string> m_ManifestPath;
    std::optional<std::string> m_Language;
    std::optional<std::string> m_Target;
    std::optional<std::string> m_Profile;
    std::vector<std::string> m_Features;
    bool m_NoDefaultFeatures = false;
    bool m_Release = false;
    bool m_Locked = false;
    bool m_AllFeatures = false;
};

struct DependencyInfo
{
    std::string m_Alias;
    std::string m_Name;
    std::string m_Version;
    std::string m_SourceKind;    // "path" | "git" | "registry" | "unknown"
    std::string m_Availability;  // "available" | "missing" | "stale_lock" | "unprepared"
    std::string m_IndexCoverage; // "on_demand" | "unavailable"
    std::string m_PackageId;
    std::filesystem::path m_Root;
    std::filesystem::path m_LogicalRoot;
    std::filesystem::path m_SourceRoot;
    std::filesystem::path m_Entry;
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    std::optional<std::string> m_Reason;
};

struct WorkspaceMemberInfo
{
    std::string m_Name;
    std::string m_ManifestRelPath; // workspace-relative POSIX path e.g. "crates/a/agni.toml"
    std::filesystem::path m_Root;
    bool m_Selected = false;
};

struct VerificationCommands
{
    std::vector<std::string> m_CheckArgv;
    std::vector<std::string> m_FormatCheckArgv;
    std::optional<std::vector<std::string>> m_TestArgv;
    std::optional<std::string> m_TestUnavailableReason;
};

struct ProjectSnapshot
{
    enum class Kind
    {
        OutsideProject,
        VirtualWorkspace,
        Package,
        Error,
    };

    Kind m_Kind = Kind::OutsideProject;
    QueryStatus m_Status = QueryStatus::Ok;
    std::optional<QueryError> m_Error;
    std::vector<QueryWarning> m_Warnings;
    std::vector<std::string> m_MissingScopes;

    // Effective selection
    LanguageMode m_LanguageMode = k_DefaultLanguageMode;
    std::string m_LanguageName = "2026";
    std::string m_LanguageSource = "default"; // "cli" | "manifest" | "default"
    std::string m_HostTarget;
    std::string m_SelectedTarget;
    std::string m_Profile = "dev";
    std::vector<std::string> m_ProfileChain = {"dev"};
    std::vector<std::string> m_EnabledFeatures;
    std::vector<std::string> m_DeclaredFeatures;

    // Workspace & package identity (logical/relative paths ONLY in public output!)
    bool m_SelectionRequired = false;
    std::filesystem::path m_WorkspaceRoot;
    std::filesystem::path m_PackageRoot;
    std::string m_ManifestRelPath; // relative POSIX path (e.g. "agni.toml" or "member/agni.toml")
    std::optional<std::string> m_LockRelPath;
    std::string m_LockState = "none"; // "none" | "valid" | "missing" | "stale" | "invalid"
    std::string m_PackageName;
    std::string m_PackageVersion;
    std::string m_EntryRelPath;
    std::vector<std::string> m_InstructionPaths;     // e.g. ["AGENTS.md"] (paths ONLY, NEVER contents!)
    std::vector<std::string> m_FormatterConfigPaths; // e.g. [".agni-fmt.toml"]
    std::vector<WorkspaceMemberInfo> m_Members;
    std::vector<DependencyInfo> m_Dependencies;
    VerificationCommands m_Verification;

    // Resolved package graph when lock/resolution succeeded read-only
    std::optional<Project::Graph> m_Graph;
    std::map<std::string, std::vector<std::string>> m_FeatureSets;
};

[[nodiscard]]
auto SanitizeManifestDisplayPath(std::string_view rawPath) -> std::string;
[[nodiscard]]
auto InspectProjectReadOnly(const ProjectQueryOptions& opts) -> ProjectSnapshot;
[[nodiscard]]
auto ExtractProjectSymbols(const ProjectSnapshot& snap, const TargetDescription& target, LanguageMode mode,
                           SymbolIndex& outIndex, std::optional<QueryError>& outError) -> bool;
[[nodiscard]]
auto ExtractDependencySymbols(const ProjectSnapshot& snap, std::string_view depAlias, const TargetDescription& target,
                              LanguageMode mode, SymbolIndex& outIndex, std::optional<QueryError>& outError) -> bool;

} // namespace Agni::Query
