#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"

namespace Agni::Project
{

enum class AccessPolicyMode : uint8_t
{
    Report,
    Enforce
};

enum class AccessDefaultDecision : uint8_t
{
    Deny,
    Allow
};

struct AccessFact
{
    std::string m_Category; // canonical category e.g. "fs.read", "net.connect", "unknown"
    std::string m_Scope;    // "runtime" or "test"
    std::string m_Symbol;   // canonical stdlib/native symbol
    std::string m_File;     // package-relative source path
    size_t m_Line = 0;

    auto operator==(const AccessFact&) const -> bool = default;
};

struct PackageAccessSummary
{
    std::string m_PackageId;
    std::string m_PackageName;
    std::string m_Version;
    std::string m_SourceKind; // "workspace", "path", "git", "registry"
    std::string m_ImplementationDigest;
    std::vector<AccessFact> m_DirectFacts;
    std::set<std::string> m_DirectRuntime;
    std::set<std::string> m_DirectTest;
    std::set<std::string> m_TransitiveRuntime;
    std::map<std::string, std::vector<std::string>> m_WitnessPaths; // category -> witness package chain
};

struct AccessGrant
{
    std::string m_Member;
    std::vector<std::string> m_Via;
    std::string m_Package;
    std::string m_Source;
    std::string m_Scope; // "runtime", "test", "all"
    std::set<std::string> m_Allow;
    std::set<std::string> m_Deny;
};

struct AccessPolicyConfig
{
    uint32_t m_Version = 1;
    AccessPolicyMode m_Mode = AccessPolicyMode::Report;
    AccessDefaultDecision m_Default = AccessDefaultDecision::Deny;
    AccessDefaultDecision m_Unknown = AccessDefaultDecision::Deny;
    std::set<std::string> m_WorkspaceDeny;
    std::vector<AccessGrant> m_Grants;
    std::filesystem::path m_SourcePath;
};

struct AccessViolation
{
    std::string m_PackageId;
    std::string m_PackageName;
    std::string m_Category;
    std::string m_Scope;
    std::vector<std::string> m_Path; // dependency chain from root
    std::string m_Reason;
    std::string m_Remediation;
    std::string m_File;
    size_t m_Line = 0;
};

struct AccessReport
{
    uint32_t m_SchemaVersion = 1;
    std::string m_CatalogRevision = "agni-access-catalog/1";
    std::string m_EntryPackage;
    std::string m_Target;
    std::string m_Profile;
    std::map<std::string, PackageAccessSummary> m_Packages;
    std::vector<AccessViolation> m_Violations;
    bool m_HasPolicy = false;
    AccessPolicyMode m_PolicyMode = AccessPolicyMode::Report;
    bool m_EnforcedFailure = false;
    bool m_Complete = true;
};

struct AccessDiff
{
    std::vector<std::string> m_AddedPackages;
    std::vector<std::string> m_RemovedPackages;
    std::map<std::string, std::set<std::string>> m_AddedRuntime;
    std::map<std::string, std::set<std::string>> m_RemovedRuntime;
    std::map<std::string, std::set<std::string>> m_AddedTransitive;
    std::map<std::string, std::set<std::string>> m_RemovedTransitive;
};

[[nodiscard]]
auto IsValidAccessCategory(std::string_view category) -> bool;

[[nodiscard]]
auto ParseAccessPolicy(std::string_view tomlText, const std::filesystem::path& sourcePath)
    -> std::expected<AccessPolicyConfig, Error>;

[[nodiscard]]
auto LoadAccessPolicyIfPresent(const std::filesystem::path& workspaceRoot)
    -> std::expected<std::optional<AccessPolicyConfig>, Error>;

[[nodiscard]]
auto AnalyzeGraphAccess(const Graph& graph, const std::string& targetName, const std::string& profileName,
                        const AccessPolicyConfig* policy = nullptr) -> AccessReport;

[[nodiscard]]
auto EvaluateAccessPolicy(const Graph& graph, const AccessReport& report, const AccessPolicyConfig& policy)
    -> std::vector<AccessViolation>;

[[nodiscard]]
auto FormatAccessReportJson(const AccessReport& report) -> std::string;

[[nodiscard]]
auto FormatAccessReportText(const AccessReport& report) -> std::string;

[[nodiscard]]
auto DiffAccessReportJson(std::string_view previousJson, const AccessReport& current)
    -> std::expected<AccessDiff, Error>;

[[nodiscard]]
auto FormatAccessDiffJson(const AccessDiff& diff) -> std::string;

[[nodiscard]]
auto FormatAccessDiffText(const AccessDiff& diff) -> std::string;

} // namespace Agni::Project
