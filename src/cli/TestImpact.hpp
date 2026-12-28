#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Agni::Cli
{

struct ImpactEdge
{
    std::string m_Consumer;
    std::string m_Provider;
    std::string m_Kind; // "import", "fixture", "unit_test", "integration_test", "prerequisite"

    auto operator==(const ImpactEdge&) const -> bool = default;
    auto operator<(const ImpactEdge& other) const -> bool
    {
        if (m_Consumer != other.m_Consumer)
        {
            return m_Consumer < other.m_Consumer;
        }
        if (m_Provider != other.m_Provider)
        {
            return m_Provider < other.m_Provider;
        }
        return m_Kind < other.m_Kind;
    }
};

struct ImpactTestRoot
{
    std::string m_Id;         // "unit::<module>::<name>" or "program::<rel>"
    std::string m_SourceNode; // workspace-relative file path
    bool m_IsUnit = true;
    std::string m_ProgramRel;
    bool m_UntrackedBehavior = false;
    std::vector<std::string> m_Prerequisites;

    auto operator==(const ImpactTestRoot&) const -> bool = default;
};

struct TestImpactGraph
{
    uint32_t m_SchemaVersion = 1;
    std::string m_ConfigKey;
    std::string m_Generation;
    bool m_Complete = true;
    std::map<std::string, std::string> m_NodeFingerprints;
    std::vector<ImpactEdge> m_Edges;
    std::vector<ImpactTestRoot> m_TestRoots;
    std::set<std::string> m_UnknownDispatchNodes;

    auto operator==(const TestImpactGraph&) const -> bool = default;
};

struct TestImpactRequest
{
    const TestImpactGraph* m_Previous = nullptr;
    const TestImpactGraph* m_Current = nullptr;
    std::string m_ExpectedConfigKey;
    std::set<std::string> m_UnresolvedFailures;
    std::set<std::string> m_MandatorySmoke;
    std::optional<std::set<std::string>> m_ExplicitFilter;
    size_t m_ShardIndex = 0; // 1-based when m_ShardCount > 0
    size_t m_ShardCount = 0;
};

struct TestImpactSelection
{
    bool m_FallbackFull = false;
    std::string m_FallbackReason;
    std::string m_SelectionReason;
    std::string m_ScopeStatus; // "selected", "empty_no_changes", "fallback_full", "partial_filter"
    bool m_PartialDueToFilter = false;
    std::vector<std::string> m_DeltaNodes;
    std::vector<std::string> m_Selected;
    std::vector<std::string> m_SelectedBeforeShard;
    std::vector<std::string> m_OmittedDueToFilter;
    std::vector<std::string> m_UnresolvedFailuresIncluded;
    std::map<std::string, std::vector<std::string>> m_Reasons;
    std::map<std::string, std::vector<std::string>> m_ShortestPaths;
    size_t m_TotalInventory = 0;
    size_t m_ShardIndex = 0;
    size_t m_ShardCount = 0;
    double m_ElapsedMs = 0.0;
};

[[nodiscard]]
auto IsGlobalImpactTrigger(const std::string& relPath) -> bool;

[[nodiscard]]
auto SelectAffectedTests(const TestImpactRequest& request) -> TestImpactSelection;

[[nodiscard]]
auto BuildPackageImpactGraph(const std::filesystem::path& root, const std::string& configKey,
                             const std::map<std::string, std::string>& snapshot, const std::string& packageName)
    -> TestImpactGraph;

[[nodiscard]]
auto FormatTestImpactGraph(const TestImpactGraph& graph) -> std::string;

[[nodiscard]]
auto ParseTestImpactGraph(const std::string& text) -> std::optional<TestImpactGraph>;

[[nodiscard]]
auto LoadTestImpactGraph(const std::filesystem::path& path, const std::string& expectedConfigKey)
    -> std::optional<TestImpactGraph>;

[[nodiscard]]
auto SaveTestImpactGraph(const std::filesystem::path& path, const TestImpactGraph& graph) -> bool;

[[nodiscard]]
auto FormatAffectedExplanation(const TestImpactSelection& selection) -> std::string;

[[nodiscard]]
auto FormatImpactReportJson(const TestImpactSelection& selection, const std::string& configKey) -> std::string;

} // namespace Agni::Cli
