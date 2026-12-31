#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Cli
{
struct CoverageLineEntry
{
    uint32_t m_Line = 0u;
    uint64_t m_Hits = 0u;
    uint32_t m_BranchCovered = 0u;
    uint32_t m_BranchTotal = 0u;
};

struct CoverageBranchEntry
{
    uint32_t m_Line = 0u;
    uint64_t m_TrueHits = 0u;
    uint64_t m_FalseHits = 0u;
};

struct CoverageFileEntry
{
    std::string m_Path;
    std::vector<CoverageLineEntry> m_Lines;
    std::vector<CoverageBranchEntry> m_Branches;
    double m_LinePct = 0.0;
    double m_BranchPct = 0.0;
    uint64_t m_LinesTotal = 0u;
    uint64_t m_LinesCovered = 0u;
    uint64_t m_BranchesTotal = 0u;
    uint64_t m_BranchesCovered = 0u;
};

struct CoverageSummary
{
    std::vector<CoverageFileEntry> m_Files;
    double m_TotalLinePct = 0.0;
    double m_TotalBranchPct = 0.0;
    uint64_t m_TotalLines = 0u;
    uint64_t m_TotalLinesCovered = 0u;
    uint64_t m_TotalBranches = 0u;
    uint64_t m_TotalBranchesCovered = 0u;
};

// Creates profrawDir and removes stale .profraw / merged.profdata / profraw.list files.
[[nodiscard]]
auto PrepareCoverageDir(const std::filesystem::path& profrawDir) -> std::expected<void, Project::Error>;

// Merges .profraw files in profrawDir with llvm-profdata and exports line + branch coverage
// with llvm-cov across all provided instrumented test binaries.
[[nodiscard]]
auto CollectCoverageReport(const std::filesystem::path& profrawDir, const std::vector<std::filesystem::path>& binaries,
                           const std::filesystem::path& packageRoot) -> std::expected<CoverageSummary, Project::Error>;

// Formats `"files":[...],"total_line_pct":...,"total_branch_pct":...` (no outer braces).
[[nodiscard]]
auto FormatCoverageJsonFields(const CoverageSummary& summary) -> std::string;

[[nodiscard]]
auto FormatCoverageJson(const CoverageSummary& summary) -> std::string;

[[nodiscard]]
auto FormatCoverageLcov(const CoverageSummary& summary) -> std::string;

[[nodiscard]]
auto FormatCoverageSummary(const CoverageSummary& summary) -> std::string;
} // namespace Agni::Cli
