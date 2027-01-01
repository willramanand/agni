#include "cli/FixCommand.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "cli/CompilerInputs.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/TestInputs.hpp"
#include "DiagnosticRender.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/ModuleSession.hpp"
#include "lint/OoSyntaxMigration.hpp"
#include "LintPolicy.hpp"
#include "model/LanguageMode.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "modules/SourcePlan.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "sema/CheckProgram.hpp"
#include "source/ShippedStd.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;

namespace
{
struct FixEdit
{
    std::size_t m_Start = 0;
    std::size_t m_End = 0;
    std::size_t m_Line = 0;
    std::size_t m_Column = 0;
    std::string m_Replacement;
    std::string m_OriginalSha256;
    std::string m_Code;
    std::string m_Message;
    std::string m_Rule;
    std::string m_MigrationId;
    std::size_t m_FixId = 0;
    std::size_t m_EditIndex = 0;
};
auto DependencyRoots(const Project::Graph& graph, const Fs::path& normRoot) -> std::vector<Fs::path>
{
    std::vector<Fs::path> roots;
    for (const auto& [k_Id, k_Pkg] : graph.m_Packages)
    {
        if (k_Id == graph.m_Entry || k_Pkg.m_Root.empty())
        {
            continue;
        }
        std::error_code ec;
        const auto k_Canon = Fs::weakly_canonical(k_Pkg.m_Root, ec);
        if (ec || k_Canon == normRoot)
        {
            continue;
        }
        const auto k_Rel = k_Canon.lexically_relative(normRoot);
        if (!k_Rel.empty() && *k_Rel.begin() != "..")
        {
            roots.push_back(k_Canon);
        }
    }
    return roots;
}
auto ResolveFixTargetPath(const Fs::path& root, const Fs::path& normRootRaw, const Fs::path& normRoot,
                          const std::vector<Fs::path>& excludedRoots, const std::string& rawFile)
    -> std::expected<std::optional<std::pair<Fs::path, std::string>>, Project::Error>
{
    const Fs::path k_InputPath(rawFile);
    std::error_code ec;
    const auto k_AbsInput = Fs::absolute(k_InputPath, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot resolve fix target path"));
    }
    const Fs::path k_RawAbs = k_AbsInput.lexically_normal();
    const Fs::path k_RawRelRaw = k_RawAbs.lexically_relative(normRootRaw);
    const Fs::path k_RawRelCanon = k_RawAbs.lexically_relative(normRoot);
    if (!k_RawRelRaw.empty() && *k_RawRelRaw.begin() != "..")
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_RawRelRaw, "fix target source"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    else if (!k_RawRelCanon.empty() && *k_RawRelCanon.begin() != "..")
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_RawRelCanon, "fix target source"); !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    const auto k_AbsFile = Fs::weakly_canonical(k_InputPath, ec);
    if (ec)
    {
        return std::optional<std::pair<Fs::path, std::string>>(std::nullopt);
    }
    const auto k_Rel = k_AbsFile.lexically_relative(normRoot);
    if (k_Rel.empty() || *k_Rel.begin() == "..")
    {
        return std::optional<std::pair<Fs::path, std::string>>(std::nullopt);
    }
    for (const auto& depRoot : excludedRoots)
    {
        const auto k_DepRel = k_AbsFile.lexically_relative(depRoot);
        if (!k_DepRel.empty() && *k_DepRel.begin() != "..")
        {
            return std::optional<std::pair<Fs::path, std::string>>(std::nullopt);
        }
    }
    if (const auto k_Ok = Agni::TryRequireNoLinks(root, k_Rel, "fix target source"); !k_Ok)
    {
        return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
    }
    return std::optional<std::pair<Fs::path, std::string>>(
        std::pair<Fs::path, std::string>{k_AbsFile, k_Rel.generic_string()});
}
void ApplyEmptyLineExpansion(const std::string& text, std::vector<FixEdit>& kept)
{
    for (std::size_t i = 0; i < kept.size(); ++i)
    {
        if (!kept[i].m_Replacement.empty())
        {
            continue;
        }
        std::size_t lineStart = kept[i].m_Start;
        while (lineStart > 0 && text[lineStart - 1] != '\n')
        {
            --lineStart;
        }
        bool blankBefore = true;
        for (std::size_t k = lineStart; k < kept[i].m_Start; ++k)
        {
            if (text[k] != ' ' && text[k] != '\t')
            {
                blankBefore = false;
                break;
            }
        }
        std::size_t lineEndPos = kept[i].m_End;
        while (lineEndPos < text.size() &&
               (text[lineEndPos] == ' ' || text[lineEndPos] == '\t' || text[lineEndPos] == '\r'))
        {
            ++lineEndPos;
        }
        const bool k_OwnLineAfter = lineEndPos == text.size() || text[lineEndPos] == '\n';
        if (blankBefore && k_OwnLineAfter)
        {
            const std::size_t k_NewEnd = lineEndPos == text.size() ? lineEndPos : lineEndPos + 1;
            const bool k_OkPrev = i == 0 || lineStart >= kept[i - 1].m_End;
            const bool k_OkNext = i + 1 == kept.size() || k_NewEnd <= kept[i + 1].m_Start;
            if (k_OkPrev && k_OkNext)
            {
                kept[i].m_Start = lineStart;
                kept[i].m_End = k_NewEnd;
            }
        }
    }
}
auto ApplyEditsInMemory(std::string updated, const std::vector<FixEdit>& kept) -> std::string
{
    for (std::size_t i = kept.size(); i > 0; --i)
    {
        const auto& e = kept[i - 1];
        updated.replace(e.m_Start, e.m_End - e.m_Start, e.m_Replacement);
    }
    return updated;
}
auto SplitDiffLines(std::string_view text) -> std::vector<std::pair<std::string_view, bool>>
{
    std::vector<std::pair<std::string_view, bool>> lines;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const std::size_t k_Nl = text.find('\n', pos);
        if (k_Nl == std::string_view::npos)
        {
            lines.emplace_back(text.substr(pos), false);
            break;
        }
        const std::string_view k_Line = text.substr(pos, k_Nl - pos);
        lines.emplace_back(k_Line, true);
        pos = k_Nl + 1;
    }
    return lines;
}
auto BuildUnifiedDiff(std::string_view relPath, std::string_view before, std::string_view after) -> std::string
{
    if (before == after)
    {
        return {};
    }
    const auto k_OldLines = SplitDiffLines(before);
    const auto k_NewLines = SplitDiffLines(after);
    const std::size_t k_OldN = k_OldLines.size();
    const std::size_t k_NewN = k_NewLines.size();
    std::size_t prefix = 0;
    while (prefix < k_OldN && prefix < k_NewN && k_OldLines[prefix] == k_NewLines[prefix])
    {
        ++prefix;
    }
    std::size_t suffix = 0;
    while (prefix + suffix < k_OldN && prefix + suffix < k_NewN &&
           k_OldLines[k_OldN - 1 - suffix] == k_NewLines[k_NewN - 1 - suffix])
    {
        ++suffix;
    }
    struct DiffOp
    {
        char m_Kind; // ' ', '-', '+'
        std::size_t m_OldIdx;
        std::size_t m_NewIdx;
    };
    std::vector<DiffOp> ops;
    ops.reserve(k_OldN + k_NewN);
    for (std::size_t i = 0; i < prefix; ++i)
    {
        ops.push_back({' ', i, i});
    }
    const std::size_t k_M = k_OldN - prefix - suffix;
    const std::size_t k_N = k_NewN - prefix - suffix;
    if (k_M > 0 || k_N > 0)
    {
        if ((k_M + 1) * (k_N + 1) <= 250000)
        {
            const std::size_t k_Stride = k_N + 1;
            std::vector<std::uint32_t> dp((k_M + 1) * k_Stride, 0);
            for (std::size_t i = k_M; i > 0; --i)
            {
                for (std::size_t j = k_N; j > 0; --j)
                {
                    if (k_OldLines[prefix + i - 1] == k_NewLines[prefix + j - 1])
                    {
                        dp[(i - 1) * k_Stride + (j - 1)] = dp[i * k_Stride + j] + 1;
                    }
                    else
                    {
                        dp[(i - 1) * k_Stride + (j - 1)] =
                            std::max(dp[i * k_Stride + (j - 1)], dp[(i - 1) * k_Stride + j]);
                    }
                }
            }
            std::size_t i = 0;
            std::size_t j = 0;
            while (i < k_M && j < k_N)
            {
                if (k_OldLines[prefix + i] == k_NewLines[prefix + j])
                {
                    ops.push_back({' ', prefix + i, prefix + j});
                    ++i;
                    ++j;
                }
                else if (dp[(i + 1) * k_Stride + j] >= dp[i * k_Stride + (j + 1)])
                {
                    ops.push_back({'-', prefix + i, prefix + j});
                    ++i;
                }
                else
                {
                    ops.push_back({'+', prefix + i, prefix + j});
                    ++j;
                }
            }
            while (i < k_M)
            {
                ops.push_back({'-', prefix + i, prefix + j});
                ++i;
            }
            while (j < k_N)
            {
                ops.push_back({'+', prefix + i, prefix + j});
                ++j;
            }
        }
        else
        {
            for (std::size_t i = 0; i < k_M; ++i)
            {
                ops.push_back({'-', prefix + i, prefix});
            }
            for (std::size_t j = 0; j < k_N; ++j)
            {
                ops.push_back({'+', prefix + k_M, prefix + j});
            }
        }
    }
    for (std::size_t k = 0; k < suffix; ++k)
    {
        ops.push_back({' ', k_OldN - suffix + k, k_NewN - suffix + k});
    }
    std::ostringstream out;
    out << "--- a/" << relPath << "\n+++ b/" << relPath << '\n';
    constexpr std::size_t k_Context = 3;
    std::size_t idx = 0;
    while (idx < ops.size())
    {
        while (idx < ops.size() && ops[idx].m_Kind == ' ')
        {
            ++idx;
        }
        if (idx == ops.size())
        {
            break;
        }
        const std::size_t k_HunkStart = idx > k_Context ? idx - k_Context : 0;
        std::size_t hunkEnd = idx;
        std::size_t tailCtx = 0;
        while (idx < ops.size())
        {
            if (ops[idx].m_Kind != ' ')
            {
                hunkEnd = idx + 1;
                tailCtx = 0;
            }
            else
            {
                ++tailCtx;
                if (tailCtx > k_Context * 2)
                {
                    break;
                }
                if (tailCtx <= k_Context)
                {
                    hunkEnd = idx + 1;
                }
            }
            ++idx;
        }
        std::size_t oldCount = 0;
        std::size_t newCount = 0;
        for (std::size_t k = k_HunkStart; k < hunkEnd; ++k)
        {
            if (ops[k].m_Kind != '+')
            {
                ++oldCount;
            }
            if (ops[k].m_Kind != '-')
            {
                ++newCount;
            }
        }
        const std::size_t k_OldStart = oldCount == 0 ? ops[k_HunkStart].m_OldIdx : ops[k_HunkStart].m_OldIdx + 1;
        const std::size_t k_NewStart = newCount == 0 ? ops[k_HunkStart].m_NewIdx : ops[k_HunkStart].m_NewIdx + 1;
        out << "@@ -" << k_OldStart << ',' << oldCount << " +" << k_NewStart << ',' << newCount << " @@\n";
        for (std::size_t k = k_HunkStart; k < hunkEnd; ++k)
        {
            const auto& op = ops[k];
            const auto k_Line = op.m_Kind == '+' ? k_NewLines[op.m_NewIdx] : k_OldLines[op.m_OldIdx];
            out << op.m_Kind << k_Line.first << '\n';
            if (!k_Line.second)
            {
                out << "\\ No newline at end of file\n";
            }
        }
    }
    return out.str();
}
auto EditLabel(const FixEdit& e) -> std::string
{
    std::string tag = !e.m_Rule.empty() ? e.m_Rule : e.m_Code;
    if (tag.empty())
    {
        tag = "fix";
    }
    return tag + "@" + std::to_string(e.m_Start) + ".." + std::to_string(e.m_End);
}
auto RejectOverlappingFixes(const std::vector<FixEdit>& edits, const std::string& relStr)
    -> std::expected<void, Project::Error>
{
    for (std::size_t i = 1; i < edits.size(); ++i)
    {
        const auto& prev = edits[i - 1];
        const auto& curr = edits[i];
        const bool k_Overlaps = curr.m_Start < prev.m_End;
        const bool k_SameInsert =
            prev.m_Start == prev.m_End && curr.m_Start == curr.m_End && prev.m_Start == curr.m_Start;
        if (k_Overlaps || k_SameInsert)
        {
            return std::unexpected(Project::Error("PKG0011", "overlapping edits in " + relStr + ": " + EditLabel(prev) +
                                                                 " conflicts with " + EditLabel(curr)));
        }
    }
    return {};
}
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct ParsedMigrationDiagnostics
{
    std::map<Fs::path, std::vector<FixEdit>> m_ByFile;
    std::map<Fs::path, std::string> m_RelNames;
    std::vector<DeferredMigrationItem> m_Deferred;
    std::size_t m_MachineFixGroups = 0;
};
auto CollectMigrationDiagnostics(const Agni::Protocol::Json& diagnostics, const Fs::path& root,
                                 const Fs::path& normRoot, const Fs::path& normRootRaw,
                                 const std::vector<Fs::path>& excludedRoots, std::string_view migrateTarget)
    -> std::expected<ParsedMigrationDiagnostics, Project::Error>
{
    ParsedMigrationDiagnostics out;
    std::size_t nextFixId = 1;
    std::set<std::tuple<std::string, std::size_t, std::size_t, std::string, std::string>> seenDeferred;
    for (const auto& diag : diagnostics.Items())
    {
        const auto k_Code = diag.StringAt("code") ? *diag.StringAt("code") : std::string();
        const auto k_Severity = diag.StringAt("severity") ? *diag.StringAt("severity") : std::string();
        const auto k_Msg = diag.StringAt("message") ? *diag.StringAt("message") : std::string();
        const auto k_Rule = diag.StringAt("rule") ? *diag.StringAt("rule") : std::string();
        const auto* explicitMig = diag.StringAt("migration_id");
        const auto* guide = (explicitMig && !explicitMig->empty())
                                ? Agni::DiagnosticRules::FindMigrationGuide(*explicitMig)
                                : Agni::DiagnosticRules::MigrationGuideFor(k_Rule, k_Code);
        const std::string k_DiagMigId =
            (explicitMig && !explicitMig->empty()) ? *explicitMig : (guide ? guide->Id() : std::string());
        if (migrateTarget != "all" && k_DiagMigId != migrateTarget)
        {
            continue;
        }
        const auto* primarySpan = diag.Get("primary_span");
        const auto k_PrimaryFileRaw =
            (primarySpan && primarySpan->StringAt("file")) ? *primarySpan->StringAt("file") : std::string();
        const std::size_t k_PrimaryLine =
            static_cast<std::size_t>(primarySpan ? primarySpan->IntegerAt("start_line").value_or(0) : 0);
        const std::size_t k_PrimaryCol =
            static_cast<std::size_t>(primarySpan ? primarySpan->IntegerAt("start_column").value_or(0) : 0);

        const auto* fixes = diag.Get("fixes");
        bool hasAnyFix = false;
        bool hasReview = false;
        if (fixes && fixes->IsArray())
        {
            for (const auto& fix : fixes->Items())
            {
                hasAnyFix = true;
                const auto* applicability = fix.StringAt("applicability");
                if (applicability && *applicability == "requires_review")
                {
                    hasReview = true;
                    continue;
                }
                if (!applicability || *applicability != "machine_applicable")
                {
                    return std::unexpected(Project::Error("PKG0011", "malformed diagnostic fix missing or "
                                                                     "unsupported applicability for " +
                                                                         k_Code));
                }
                const auto* editList = fix.Get("edits");
                if (!editList || !editList->IsArray() || editList->Items().empty())
                {
                    return std::unexpected(
                        Project::Error("PKG0011", "malformed machine_applicable fix without edits for " + k_Code));
                }
                const std::size_t k_FixId = nextFixId++;
                std::size_t editIdx = 0;
                struct PendingResolvedEdit
                {
                    Fs::path m_Path;
                    std::string m_Rel;
                    FixEdit m_Edit;
                };
                std::vector<PendingResolvedEdit> pendingGroup;
                bool touchedWorkspace = false;
                bool skippedExternal = false;
                for (const auto& edit : editList->Items())
                {
                    const auto* file = edit.StringAt("file");
                    const auto* repl = edit.StringAt("replacement");
                    const auto* origSha = edit.StringAt("original_sha256");
                    const auto k_Start = edit.IntegerAt("start_byte");
                    const auto k_End = edit.IntegerAt("end_byte");
                    if (!file || !repl || !k_Start || !k_End || *k_Start < 0 || *k_End < *k_Start)
                    {
                        return std::unexpected(
                            Project::Error("PKG0011", "malformed diagnostic edit payload for " + k_Code));
                    }
                    const auto k_Resolved = ResolveFixTargetPath(root, normRootRaw, normRoot, excludedRoots, *file);
                    if (!k_Resolved)
                    {
                        return std::unexpected(k_Resolved.error());
                    }
                    if (!*k_Resolved)
                    {
                        skippedExternal = true;
                        continue;
                    }
                    touchedWorkspace = true;
                    pendingGroup.push_back({(*k_Resolved)->first,
                                            (*k_Resolved)->second,
                                            {static_cast<std::size_t>(*k_Start), static_cast<std::size_t>(*k_End),
                                             k_PrimaryLine, k_PrimaryCol, *repl, origSha ? *origSha : std::string(),
                                             k_Code, k_Msg, k_Rule, k_DiagMigId, k_FixId, editIdx++}});
                }
                if (touchedWorkspace && skippedExternal)
                {
                    return std::unexpected(Project::Error("PKG0011", "multi-edit fix for " + k_Code +
                                                                         " spans outside workspace boundary; "
                                                                         "refusing partial application"));
                }
                if (touchedWorkspace)
                {
                    for (auto& item : pendingGroup)
                    {
                        out.m_RelNames[item.m_Path] = std::move(item.m_Rel);
                        out.m_ByFile[item.m_Path].push_back(std::move(item.m_Edit));
                    }
                    ++out.m_MachineFixGroups;
                }
            }
        }
        const bool k_ShouldDefer = hasReview || (!hasAnyFix && (!k_DiagMigId.empty() || k_Severity == "error"));
        if (k_ShouldDefer)
        {
            std::string displayFile = k_PrimaryFileRaw;
            if (!k_PrimaryFileRaw.empty())
            {
                std::error_code ec;
                const auto k_AbsPrimary = Fs::weakly_canonical(Fs::path(k_PrimaryFileRaw), ec);
                if (!ec)
                {
                    const auto k_RelPrimary = k_AbsPrimary.lexically_relative(normRoot);
                    if (!k_RelPrimary.empty() && *k_RelPrimary.begin() != "..")
                    {
                        displayFile = k_RelPrimary.generic_string();
                    }
                }
            }
            const auto k_Key = std::make_tuple(displayFile, k_PrimaryLine, k_PrimaryCol, k_Code, k_Rule);
            if (seenDeferred.insert(k_Key).second)
            {
                std::string guideUrl = "docs/migration/language.md";
                if (guide && guide->m_Anchor && *guide->m_Anchor)
                {
                    guideUrl += std::string("#") + guide->m_Anchor;
                }
                out.m_Deferred.push_back({std::move(displayFile), k_PrimaryLine, k_PrimaryCol, k_Code, k_Rule,
                                          k_DiagMigId, std::move(guideUrl), k_Msg});
            }
        }
    }
    return out;
}
struct PlannedReplacement
{
    Fs::path m_FilePath;
    std::string m_RelPath;
    std::string m_OriginalSha256;
    std::string m_Updated;
};
auto FormatCommittedList(const std::vector<std::string>& committed) -> std::string
{
    if (committed.empty())
    {
        return "none";
    }
    std::string out;
    for (std::size_t i = 0; i < committed.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += committed[i];
    }
    return out;
}
auto CommitPlannedReplacements(const std::vector<PlannedReplacement>& files) -> std::expected<void, Project::Error>
{
    // Re-verify every validated SHA-256 before writing the first file so a
    // stale batch fails without modifying anything.
    for (const auto& pf : files)
    {
        const auto k_Current = Agni::ReadBounded(pf.m_FilePath, Agni::SourceSizeLimit());
        if (k_Current.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(
                Project::Error("PKG0002", "cannot re-read fix target source before commit: " + pf.m_RelPath));
        }
        const std::string k_CurrentSha = Agni::Sha256Hex(k_Current.m_Text);
        if (k_CurrentSha != pf.m_OriginalSha256)
        {
            return std::unexpected(Project::Error(
                "PKG0011", "source file changed after validation: " + pf.m_RelPath + ": expected sha256 " +
                               pf.m_OriginalSha256 + ", found " + k_CurrentSha + "; already committed: none"));
        }
    }
    // Re-check immediately before each replace to narrow the race window and
    // report any files already committed if a concurrent save lands mid-batch.
    std::vector<std::string> committed;
    committed.reserve(files.size());
    for (const auto& pf : files)
    {
        const auto k_Current = Agni::ReadBounded(pf.m_FilePath, Agni::SourceSizeLimit());
        if (k_Current.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(
                Project::Error("PKG0002", "cannot re-read fix target source before commit: " + pf.m_RelPath +
                                              "; already committed: " + FormatCommittedList(committed)));
        }
        const std::string k_CurrentSha = Agni::Sha256Hex(k_Current.m_Text);
        if (k_CurrentSha != pf.m_OriginalSha256)
        {
            return std::unexpected(
                Project::Error("PKG0011", "source file changed after validation: " + pf.m_RelPath +
                                              ": expected sha256 " + pf.m_OriginalSha256 + ", found " + k_CurrentSha +
                                              "; already committed: " + FormatCommittedList(committed)));
        }
        if (const auto k_Ok = Agni::TryReplaceFileContents(pf.m_FilePath, pf.m_Updated); !k_Ok)
        {
            return std::unexpected(
                Project::Error("PKG0002", k_Ok.error() + "; already committed: " + FormatCommittedList(committed)));
        }
        committed.push_back(pf.m_RelPath);
    }
    return {};
}
} // namespace

auto FixRequest::Check(const Project::Graph& inputs, const Project::FeatureSets& features,
                       const char* diagnosticsVersion, bool unitTests) const
    -> std::expected<ProcessOutput, Project::Error>
{
    const auto k_CompilerRes = Agni::TryExecutablePath();
    if (!k_CompilerRes)
    {
        return std::unexpected(Project::Error("PKG0002", k_CompilerRes.error()));
    }
    const Fs::path& compiler = *k_CompilerRes;
    const auto& entry = inputs.m_Packages.at(inputs.m_Entry);
    const auto k_StateDir = std::string(".agni");
    if (!m_CustomCache)
    {
        if (const auto k_Ok = Agni::TryRequireNoLinks(m_Root, Fs::path(k_StateDir) / "compiler", "cache directory");
            !k_Ok)
        {
            return std::unexpected(Project::Error("PKG0002", k_Ok.error()));
        }
    }
    const auto k_CacheRoot = m_CustomCache ? m_CustomCacheRoot : (m_Root / k_StateDir / "compiler");
    const auto k_PlanText = Project::TryRenderSourcePlan(inputs, features, m_ProfileChain);
    if (!k_PlanText)
    {
        return std::unexpected(k_PlanText.error());
    }
    auto plan = PlanFile::Create(*k_PlanText);
    if (!plan)
    {
        return std::unexpected(plan.error());
    }
    std::optional<PlanFile> moduleList;
    std::vector<std::string> cmd{compiler.string(),
                                 "check",
                                 entry.m_Entry.string(),
                                 "--source-plan",
                                 plan->Path().string(),
                                 "--cache-root",
                                 k_CacheRoot.string(),
                                 "--target",
                                 m_Selected.m_Name,
                                 "--lint",
                                 "--format",
                                 "json",
                                 "--diagnostics-version",
                                 diagnosticsVersion};
    const Agni::LanguageMode k_EffectiveLanguage = m_Build.m_LanguageMode.value_or(entry.m_LanguageMode);
    if (k_EffectiveLanguage != Agni::LanguageMode::Legacy || m_Build.m_LanguageMode.has_value() ||
        entry.m_LanguageModeExplicit)
    {
        cmd.push_back("--language=" + std::string(Agni::LanguageModeName(k_EffectiveLanguage)));
    }
    if (unitTests)
    {
        cmd.emplace_back("--test");
        const auto k_TestModules = TestModuleNames(entry);
        if (!k_TestModules)
        {
            return std::unexpected(k_TestModules.error());
        }
        if (!k_TestModules->empty())
        {
            std::string listed;
            for (const auto& name : *k_TestModules)
            {
                listed += name + '\n';
            }
            auto listFile = PlanFile::Create(listed);
            if (!listFile)
            {
                return std::unexpected(listFile.error());
            }
            moduleList.emplace(std::move(*listFile));
            cmd.insert(cmd.end(), {"--test-modules", moduleList->Path().string()});
        }
    }
    if (m_Build.m_Release)
    {
        cmd.emplace_back("--release");
    }
    if (!m_Cpu.empty())
    {
        cmd.push_back("--cpu=" + m_Cpu);
    }
    for (const auto& change : m_TargetFeatures)
    {
        cmd.push_back("--target-feature=" + change);
    }
    if (!m_Build.m_ErrorLimit.empty())
    {
        cmd.insert(cmd.end(), {"--error-limit", m_Build.m_ErrorLimit});
    }
    if (!m_Build.m_BorrowScale.empty())
    {
        cmd.insert(cmd.end(), {"--borrow-work-scale", m_Build.m_BorrowScale});
    }
    if (!m_PriorityFlag.empty())
    {
        cmd.push_back("--priority=" + m_PriorityFlag);
    }
    auto res = Agni::TryCaptureProcess(cmd, SIZE_MAX, false, 0, nullptr, nullptr, &m_DiagEnvironment);
    if (!res)
    {
        return std::unexpected(Project::Error("PKG0002", res.error()));
    }
    return std::move(*res);
}

auto FixRequest::RunMigration(const ProjectFixOptions& options, ProjectReport& report) const
    -> std::expected<int, Project::Error>
{
    const auto& migrateTarget = options.m_MigrateTarget;
    const bool k_DryRun = !options.m_ApplyFlag;
    const auto& diagnosticsJsonPath = options.m_DiagnosticsJsonPath;
    if (migrateTarget.empty() || !Agni::DiagnosticRules::IsValidMigrationTarget(migrateTarget))
    {
        return std::unexpected(Project::Error("PKG0001", "unknown migration id '" + migrateTarget + "'; valid ids: " +
                                                             Agni::DiagnosticRules::ValidMigrationTargetsList()));
    }
    if (migrateTarget == "oo-syntax")
    {
        const auto& entryPkg = m_Graph.m_Packages.at(m_Graph.m_Entry);
        const Agni::LanguageMode k_Mode = m_Build.m_LanguageMode.value_or(
            entryPkg.m_LanguageModeExplicit ? entryPkg.m_LanguageMode : Agni::LanguageMode::Legacy);
        if (k_Mode == Agni::LanguageMode::Beta2026)
        {
            report.m_Migration.m_Active = true;
            report.m_Migration.m_MigrateTarget = migrateTarget;
            report.m_Migration.m_DryRun = k_DryRun;
            report.m_Migration.m_VerifiedEmptySecondDiff = true;
            if (!report.m_Json && !report.m_Quiet)
            {
                std::cerr << "No mechanical migration fixes needed for oo-syntax (already in language mode 2026)\n";
            }
            report.Emit(0);
            return 0;
        }
        std::error_code ooEc;
        const auto k_NormRoot = Fs::weakly_canonical(m_Root, ooEc);
        if (ooEc)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
        }
        const auto k_NormRootRawRes = Fs::absolute(m_Root, ooEc);
        if (ooEc)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
        }
        const auto k_NormRootRaw = k_NormRootRawRes.lexically_normal();
        const auto k_ExcludedRoots = DependencyRoots(m_Graph, k_NormRoot);
        auto isUnderRoot = [](const Fs::path& child, const Fs::path& root) -> bool
        {
            if (root.empty())
            {
                return false;
            }
            const auto k_Rel = child.lexically_relative(root);
            return !k_Rel.empty() && *k_Rel.begin() != "..";
        };
        const auto& shippedStdRoot = Agni::ShippedStdRoot();
        const bool k_InStdRoot = !shippedStdRoot.empty() && isUnderRoot(k_NormRoot, shippedStdRoot);
        const bool k_EntryInStdRoot = k_InStdRoot && [&]()
        {
            std::error_code entryEc;
            const auto k_EntryCanon = Fs::weakly_canonical(entryPkg.m_Entry, entryEc);
            return !entryEc && isUnderRoot(k_EntryCanon, shippedStdRoot);
        }();

        const auto k_EntryRead = Agni::ReadBounded(entryPkg.m_Entry, Agni::SourceSizeLimit());
        if (k_EntryRead.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot read entry source: " + entryPkg.m_Entry.string()));
        }
        Agni::ClearThreadBail();
        Agni::Source entrySrc{entryPkg.m_Entry.string(), k_EntryRead.m_Text, {}};
        if (!entrySrc.TryValidate())
        {
            return std::unexpected(Project::Error("PKG0002", "invalid UTF-8 in entry source"));
        }
        std::optional<std::string> verifyPlanText;
        std::unique_ptr<Agni::SourcePlan> sp;
        const auto k_RenderVerifyPlan =
            [&](const Project::Graph& baseGraph, const Project::FeatureSets& features,
                const Agni::SourcePlan& resolvedPlan) -> std::expected<std::string, Project::Error>
        {
            Project::Graph verifyGraph = baseGraph;
            for (const auto& [k_PkgId, k_PlanPkg] : resolvedPlan.m_Packages)
            {
                if (k_PlanPkg.m_Language.empty())
                {
                    continue;
                }
                const auto k_ModeOpt = Agni::ParseLanguageMode(k_PlanPkg.m_Language);
                if (!k_ModeOpt)
                {
                    continue;
                }
                if (const auto k_It = verifyGraph.m_Packages.find(k_PkgId); k_It != verifyGraph.m_Packages.end())
                {
                    k_It->second.m_LanguageMode = *k_ModeOpt;
                    k_It->second.m_LanguageModeExplicit = true;
                }
            }
            return Project::TryRenderSourcePlan(verifyGraph, features, m_ProfileChain);
        };
        const auto k_AssignDepModes = [&](Agni::SourcePlan& plan, std::string_view keepLegacyId)
        {
            for (auto& [k_PkgId, pkg] : plan.m_Packages)
            {
                if (k_PkgId == plan.m_EntryPackage || k_PkgId == keepLegacyId || !pkg.m_Language.empty())
                {
                    continue;
                }
                bool isLegacy = false;
                Fs::path scanDir = pkg.m_SourceRoot.empty() ? pkg.m_Root : pkg.m_SourceRoot;
                if (scanDir.is_relative() && !pkg.m_Root.empty())
                {
                    scanDir = pkg.m_Root / scanDir;
                }
                std::error_code depEc;
                if (Fs::is_directory(scanDir, depEc) && !depEc)
                {
                    Fs::recursive_directory_iterator it(scanDir, Fs::directory_options::skip_permission_denied, depEc);
                    const Fs::recursive_directory_iterator k_End;
                    for (; !depEc && it != k_End && !isLegacy; it.increment(depEc))
                    {
                        std::error_code fileEc;
                        if (!it->is_regular_file(fileEc) || fileEc || it->path().extension() != ".agni")
                        {
                            continue;
                        }
                        const auto k_Buf = Agni::ReadBounded(it->path(), Agni::SourceSizeLimit());
                        if (k_Buf.m_Status != Agni::BoundedRead::Status::Ok)
                        {
                            continue;
                        }
                        Agni::Source depSrc{it->path().string(), k_Buf.m_Text, {}};
                        std::vector<Agni::Token> depToks;
                        Agni::Module depMod;
                        Agni::ParseOptions betaOpts;
                        betaOpts.m_LanguageMode = Agni::LanguageMode::Beta2026;
                        if (!depSrc.TryValidate() || !Agni::TryLex(depSrc, depToks) ||
                            !Agni::TryParse(depSrc, depToks, depMod, betaOpts))
                        {
                            isLegacy = true;
                            break;
                        }
                    }
                }
                pkg.m_Language = isLegacy ? "legacy" : "2026";
            }
        };
        if (!k_EntryInStdRoot)
        {
            const auto k_PlanTextRes = Project::TryRenderSourcePlan(m_Graph, m_FeatureSets, m_ProfileChain);
            if (!k_PlanTextRes)
            {
                return std::unexpected(k_PlanTextRes.error());
            }
            const std::string& planText = *k_PlanTextRes;
            sp = Agni::TryReadSourcePlan(entrySrc, Fs::path(), &planText);
            if (!sp)
            {
                return std::unexpected(Project::Error("PKG0002", "failed to read source plan for oo-syntax migration"));
            }
            k_AssignDepModes(*sp, sp->m_EntryPackage);
            const auto k_VerifyPlanTextRes = k_RenderVerifyPlan(m_Graph, m_FeatureSets, *sp);
            if (!k_VerifyPlanTextRes)
            {
                return std::unexpected(k_VerifyPlanTextRes.error());
            }
            verifyPlanText = *k_VerifyPlanTextRes;
            if (!Agni::TryReadSourcePlan(entrySrc, Fs::path(), &*verifyPlanText))
            {
                return std::unexpected(
                    Project::Error("PKG0002", "failed to validate verification source plan for oo-syntax migration"));
            }
        }
        std::vector<Agni::Token> entryTokens;
        Agni::Module entryMod;
        Agni::ParseOptions parseOpts;
        parseOpts.m_LanguageMode = k_Mode;
        if (!Agni::TryLex(entrySrc, entryTokens) || !Agni::TryParse(entrySrc, entryTokens, entryMod, parseOpts))
        {
            return std::unexpected(Project::Error("PKG0010", "failed to parse entry source for oo-syntax migration"));
        }
        const Fs::path k_EntryLoadRoot = k_EntryInStdRoot ? shippedStdRoot : entryPkg.m_Entry.parent_path();
        auto prog = Agni::LoadProgram(entrySrc, std::move(entryMod), k_EntryLoadRoot, sp.get(),
                                      Agni::BuildConfig{&m_Selected}, nullptr, nullptr, false, k_Mode);
        if (Agni::HasThreadBail())
        {
            Agni::ClearThreadBail();
            return std::unexpected(Project::Error("PKG0002", "compilation stopped during oo-syntax load"));
        }
        Agni::Check(prog, false);
        if (Agni::HasThreadBail())
        {
            Agni::ClearThreadBail();
            return std::unexpected(Project::Error("PKG0002", "compilation stopped during oo-syntax check"));
        }

        struct PlannedOoFile
        {
            Fs::path m_FilePath;
            std::string m_RelPath;
            std::string m_OriginalSha256;
            std::string m_Updated;
            std::string m_Diff;
            std::size_t m_EditCount = 0;
        };
        std::vector<PlannedOoFile> plannedOoFiles;
        std::vector<DeferredMigrationItem> preservedExceptions;
        std::size_t totalOoEdits = 0;
        std::string combinedOoDiff;
        std::set<std::string> visitedOoFiles;
        struct ExtraVerifyTarget
        {
            Fs::path m_Entry;
            Fs::path m_LoadRoot;
            bool m_UseTestPackage = false;
            std::string m_VerifyPlanText;
        };
        std::vector<ExtraVerifyTarget> extraEntriesToVerify;
        const TestPackage k_TestPackage(m_Graph);
        Project::FeatureSets testFeatureSets = m_FeatureSets;
        k_TestPackage.AddFeatures(testFeatureSets);

        auto makeVisitedKey = [](const Fs::path& p) -> std::string
        {
            std::string key = p.generic_string();
#ifdef _WIN32
            for (char& ch : key)
            {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
#endif
            return key;
        };

        const auto k_MigrateUnit = [&](const Agni::Program& targetProg,
                                       const Agni::Unit& unit) -> std::expected<bool, Project::Error>
        {
            if (!unit.m_Source || (unit.m_ShippedStd && !k_InStdRoot))
            {
                return false;
            }
            const auto k_Resolved =
                ResolveFixTargetPath(m_Root, k_NormRootRaw, k_NormRoot, k_ExcludedRoots, unit.m_Source->m_Path);
            if (!k_Resolved)
            {
                return std::unexpected(k_Resolved.error());
            }
            if (!*k_Resolved)
            {
                return false;
            }
            const Fs::path& filePath = (*k_Resolved)->first;
            const std::string& relStr = (*k_Resolved)->second;
            const std::string k_Key = makeVisitedKey(filePath);
            if (!visitedOoFiles.insert(k_Key).second)
            {
                return false;
            }
            const auto k_MigRes = Agni::CollectOoSyntaxMigrationResult(targetProg, unit);
            if (!k_MigRes.m_Error.empty())
            {
                return std::unexpected(Project::Error("PKG0011", k_MigRes.m_Error));
            }
            for (const auto& ex : k_MigRes.m_Exceptions)
            {
                const auto k_Loc = unit.m_Source->Locate(ex.m_Span);
                preservedExceptions.push_back({relStr, k_Loc.m_Start.first, k_Loc.m_Start.second, "OO-MIG", ex.m_Rule,
                                               "oo-syntax", "docs/migration/oo-syntax.md", ex.m_Reason});
            }
            if (k_MigRes.m_Edits.empty())
            {
                return false;
            }
            const auto k_Read = Agni::ReadBounded(filePath, Agni::SourceSizeLimit());
            if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
            {
                return std::unexpected(Project::Error("PKG0002", "cannot read fix target source: " + relStr));
            }
            const std::string& text = k_Read.m_Text;
            const std::string k_FileSha = Agni::Sha256Hex(text);
            std::vector<FixEdit> fileEdits;
            fileEdits.reserve(k_MigRes.m_Edits.size());
            std::size_t editIdx = 0;
            for (const auto& me : k_MigRes.m_Edits)
            {
                if (me.m_OriginalSha256 != k_FileSha)
                {
                    std::string msg = "stale oo-syntax migration edit for ";
                    msg.append(relStr);
                    msg.append(": expected sha256 ");
                    msg.append(me.m_OriginalSha256);
                    msg.append(", found ");
                    msg.append(k_FileSha);
                    return std::unexpected(Project::Error("PKG0011", msg));
                }
                if (me.m_Span.m_End > text.size() || me.m_Span.m_Start > me.m_Span.m_End)
                {
                    return std::unexpected(
                        Project::Error("PKG0011", "out-of-range oo-syntax migration edit in " + relStr));
                }
                const auto k_Loc = unit.m_Source->Locate(me.m_Span);
                fileEdits.push_back({me.m_Span.m_Start, me.m_Span.m_End, k_Loc.m_Start.first, k_Loc.m_Start.second,
                                     me.m_Replacement, me.m_OriginalSha256, "OO-MIG", me.m_Rule, me.m_Rule, "oo-syntax",
                                     0, editIdx++});
            }
            std::sort(fileEdits.begin(), fileEdits.end(),
                      [](const FixEdit& a, const FixEdit& b)
                      {
                          return std::tie(a.m_Start, a.m_End, a.m_EditIndex) <
                                 std::tie(b.m_Start, b.m_End, b.m_EditIndex);
                      });
            if (const auto k_Ok = RejectOverlappingFixes(fileEdits, relStr); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            std::string updated = ApplyEditsInMemory(text, fileEdits);
            if (updated != text)
            {
                std::string diff = BuildUnifiedDiff(relStr, text, updated);
                totalOoEdits += fileEdits.size();
                combinedOoDiff += diff;
                plannedOoFiles.push_back(
                    {filePath, relStr, k_FileSha, std::move(updated), std::move(diff), fileEdits.size()});
                return true;
            }
            return false;
        };

        for (const auto& unitPtr : prog.m_Units)
        {
            if (!unitPtr)
            {
                continue;
            }
            if (const auto k_Ok = k_MigrateUnit(prog, *unitPtr); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
        }

        // Discover remaining `.agni` files under the package source root(s) that were
        // not reached via `entryPkg.m_Entry` (e.g. unimported sibling modules or
        // alternate target/test files).
        const auto k_ShouldSkipDir = [&](const Fs::path& dirPath) -> bool
        {
            const std::string k_Name = dirPath.filename().string();
            if (k_Name.empty())
            {
                return false;
            }
            if (k_Name.starts_with('.'))
            {
                return true;
            }
            std::error_code dirEc;
            const auto k_Canon = Fs::weakly_canonical(dirPath, dirEc);
            if (dirEc)
            {
                return true;
            }
            // Skip build/output/vendor dirs at the project root, and compile-fail
            // fixture directories (`tests/reject`, `tests/compile_fail`) that are
            // intentionally invalid under type/ownership checking.
            if (k_Canon.parent_path() == k_NormRoot && (k_Name == "build" || k_Name == "target" || k_Name == "vendor" ||
                                                        k_Name == "third_party" || k_Name == "node_modules"))
            {
                return true;
            }
            if (k_Canon.parent_path() == k_NormRoot / "tests" &&
                (k_Name == "reject" || k_Name == "compile_fail" || k_Name == "fail"))
            {
                return true;
            }
            if (k_Canon != k_NormRoot && Fs::is_regular_file(k_Canon / "agni.toml", dirEc) && !dirEc)
            {
                return true;
            }
            for (const auto& depRoot : k_ExcludedRoots)
            {
                const auto k_DepRel = k_Canon.lexically_relative(depRoot);
                if (!k_DepRel.empty() && *k_DepRel.begin() != "..")
                {
                    return true;
                }
            }
            return false;
        };

        std::error_code canonEc;
        const Fs::path k_CanonSourceRoot =
            entryPkg.m_SourceRoot.empty() ? Fs::path{} : Fs::weakly_canonical(entryPkg.m_SourceRoot, canonEc);
        const bool k_HasSourceRoot = !canonEc && !k_CanonSourceRoot.empty();
        canonEc.clear();
        const auto k_EntryParentRaw = entryPkg.m_Entry.parent_path();
        const Fs::path k_CanonEntryParent =
            k_EntryParentRaw.empty() ? Fs::path{} : Fs::weakly_canonical(k_EntryParentRaw, canonEc);
        const bool k_HasEntryParent = !canonEc && !k_CanonEntryParent.empty();

        std::vector<Fs::path> scanRoots;
        std::set<std::string> seenScanRoots;
        const auto k_AddScanRoot = [&](const Fs::path& candidate)
        {
            if (candidate.empty())
            {
                return;
            }
            std::error_code rootEc;
            if (!Fs::is_directory(candidate, rootEc) || rootEc)
            {
                return;
            }
            const auto k_Canon = Fs::weakly_canonical(candidate, rootEc);
            if (rootEc)
            {
                return;
            }
            if (seenScanRoots.insert(makeVisitedKey(k_Canon)).second)
            {
                scanRoots.push_back(k_Canon);
            }
        };
        if (k_HasSourceRoot)
        {
            k_AddScanRoot(k_CanonSourceRoot);
        }
        if (k_HasEntryParent)
        {
            k_AddScanRoot(k_CanonEntryParent);
        }
        k_AddScanRoot(k_NormRoot / "tests");
        k_AddScanRoot(k_NormRoot / "examples");

        std::vector<Fs::path> extraCandidates;
        std::set<std::string> seenCandidateKeys;
        for (const auto& scanRoot : scanRoots)
        {
            std::error_code walkEc;
            Fs::recursive_directory_iterator it(scanRoot, Fs::directory_options::skip_permission_denied, walkEc);
            const Fs::recursive_directory_iterator k_End;
            for (; !walkEc && it != k_End; it.increment(walkEc))
            {
                std::error_code entryEc;
                if (it->is_symlink(entryEc) || entryEc)
                {
                    if (it->is_directory(entryEc))
                    {
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (it->is_directory(entryEc) && !entryEc)
                {
                    if (k_ShouldSkipDir(it->path()))
                    {
                        it.disable_recursion_pending();
                    }
                    continue;
                }
                if (!it->is_regular_file(entryEc) || entryEc || it->path().extension() != ".agni")
                {
                    continue;
                }
                const auto k_Resolved =
                    ResolveFixTargetPath(m_Root, k_NormRootRaw, k_NormRoot, k_ExcludedRoots, it->path().string());
                if (!k_Resolved)
                {
                    return std::unexpected(k_Resolved.error());
                }
                if (!*k_Resolved)
                {
                    continue;
                }
                const std::string k_Key = makeVisitedKey((*k_Resolved)->first);
                if (!visitedOoFiles.contains(k_Key) && seenCandidateKeys.insert(k_Key).second)
                {
                    extraCandidates.push_back((*k_Resolved)->first);
                }
            }
        }
        std::sort(extraCandidates.begin(), extraCandidates.end(),
                  [](const Fs::path& a, const Fs::path& b)
                  {
                      return a.generic_string() < b.generic_string();
                  });

        for (const auto& extraPath : extraCandidates)
        {
            if (visitedOoFiles.contains(makeVisitedKey(extraPath)))
            {
                continue;
            }
            const auto k_ExtraRead = Agni::ReadBounded(extraPath, Agni::SourceSizeLimit());
            if (k_ExtraRead.m_Status != Agni::BoundedRead::Status::Ok)
            {
                return std::unexpected(
                    Project::Error("PKG0002", "cannot read source for oo-syntax migration: " + extraPath.string()));
            }
            Agni::ClearThreadBail();
            Agni::Source extraSrc{extraPath.string(), k_ExtraRead.m_Text, {}};
            if (!extraSrc.TryValidate())
            {
                return std::unexpected(Project::Error("PKG0002", "invalid UTF-8 in source: " + extraPath.string()));
            }
            std::vector<Agni::Token> extraTokens;
            Agni::Module extraMod;
            if (!Agni::TryLex(extraSrc, extraTokens) || !Agni::TryParse(extraSrc, extraTokens, extraMod, parseOpts))
            {
                return std::unexpected(
                    Project::Error("PKG0010", "failed to parse source for oo-syntax migration: " + extraPath.string()));
            }
            const bool k_ExtraInStdRoot = k_InStdRoot && isUnderRoot(extraPath, shippedStdRoot);
            const bool k_InSourceRoot = k_HasSourceRoot && isUnderRoot(extraPath, k_CanonSourceRoot);
            const bool k_InEntryParent =
                !k_InSourceRoot && k_HasEntryParent && isUnderRoot(extraPath, k_CanonEntryParent);
            const bool k_UseTestPackage = !k_ExtraInStdRoot && !k_InSourceRoot && !k_InEntryParent;
            Fs::path loadRoot = extraPath.parent_path();
            if (k_ExtraInStdRoot)
            {
                loadRoot = shippedStdRoot;
            }
            else if (k_InSourceRoot)
            {
                loadRoot = k_CanonSourceRoot;
            }
            else if (k_InEntryParent)
            {
                loadRoot = k_CanonEntryParent;
            }
            std::unique_ptr<Agni::SourcePlan> extraSp;
            std::string extraVerifyPlanText;
            Fs::path extraLoadRoot = loadRoot;
            if (!k_ExtraInStdRoot)
            {
                Project::Graph extraGraph;
                if (k_UseTestPackage)
                {
                    extraGraph = k_TestPackage.GraphFor(extraPath);
                }
                else
                {
                    extraGraph = m_Graph;
                    auto& extraPkg = extraGraph.m_Packages.at(extraGraph.m_Entry);
                    extraPkg.m_Root = k_NormRoot;
                    extraPkg.m_Entry = extraPath;
                    extraPkg.m_SourceRoot = loadRoot;
                }
                const auto& extraFeatures = k_UseTestPackage ? testFeatureSets : m_FeatureSets;
                const auto k_ExtraPlanTextRes = Project::TryRenderSourcePlan(extraGraph, extraFeatures, m_ProfileChain);
                if (!k_ExtraPlanTextRes)
                {
                    return std::unexpected(k_ExtraPlanTextRes.error());
                }
                extraSp = Agni::TryReadSourcePlan(extraSrc, Fs::path(), &*k_ExtraPlanTextRes);
                if (!extraSp)
                {
                    return std::unexpected(Project::Error(
                        "PKG0002", "failed to read source plan for oo-syntax migration: " + extraPath.string()));
                }
                const std::string k_KeepLegacyId =
                    k_UseTestPackage ? (sp ? sp->m_EntryPackage : std::string{}) : extraSp->m_EntryPackage;
                k_AssignDepModes(*extraSp, k_KeepLegacyId);
                const auto k_ExtraVerifyPlanRes = k_RenderVerifyPlan(extraGraph, extraFeatures, *extraSp);
                if (!k_ExtraVerifyPlanRes)
                {
                    return std::unexpected(k_ExtraVerifyPlanRes.error());
                }
                extraVerifyPlanText = *k_ExtraVerifyPlanRes;
                if (!Agni::TryReadSourcePlan(extraSrc, Fs::path(), &extraVerifyPlanText))
                {
                    return std::unexpected(Project::Error(
                        "PKG0002",
                        "failed to validate verification source plan for oo-syntax migration: " + extraPath.string()));
                }
                if (k_UseTestPackage)
                {
                    extraLoadRoot = extraGraph.m_Packages.at(extraGraph.m_Entry).m_SourceRoot;
                }
            }
            auto extraProg = Agni::LoadProgram(extraSrc, std::move(extraMod), extraLoadRoot, extraSp.get(),
                                               Agni::BuildConfig{&m_Selected}, nullptr, nullptr, false, k_Mode);
            if (Agni::HasThreadBail())
            {
                Agni::ClearThreadBail();
                return std::unexpected(
                    Project::Error("PKG0002", "compilation stopped during oo-syntax load: " + extraPath.string()));
            }
            Agni::Check(extraProg, false);
            if (Agni::HasThreadBail())
            {
                Agni::ClearThreadBail();
                return std::unexpected(
                    Project::Error("PKG0002", "compilation stopped during oo-syntax check: " + extraPath.string()));
            }
            bool extraChanged = false;
            for (const auto& extraUnitPtr : extraProg.m_Units)
            {
                if (!extraUnitPtr)
                {
                    continue;
                }
                const auto k_Changed = k_MigrateUnit(extraProg, *extraUnitPtr);
                if (!k_Changed)
                {
                    return std::unexpected(k_Changed.error());
                }
                extraChanged = extraChanged || *k_Changed;
            }
            if (extraChanged)
            {
                extraEntriesToVerify.push_back({extraPath, loadRoot, k_UseTestPackage, std::move(extraVerifyPlanText)});
            }
        }

        if (!k_DryRun)
        {
            std::vector<PlannedReplacement> ooReplacements;
            ooReplacements.reserve(plannedOoFiles.size());
            for (const auto& pf : plannedOoFiles)
            {
                ooReplacements.push_back({pf.m_FilePath, pf.m_RelPath, pf.m_OriginalSha256, pf.m_Updated});
            }
            if (const auto k_Ok = CommitPlannedReplacements(ooReplacements); !k_Ok)
            {
                return std::unexpected(k_Ok.error());
            }
            // Verify migrated sources check cleanly under language mode 2026
            // using the per-package language decisions recorded during migration.
            // Skip for shipped stdlib while OpenUnit still parses shipped std in Legacy mode.
            if (!plannedOoFiles.empty() && !k_InStdRoot && verifyPlanText)
            {
                const auto k_CompilerRes = Agni::TryExecutablePath();
                if (!k_CompilerRes)
                {
                    return std::unexpected(Project::Error("PKG0002", k_CompilerRes.error()));
                }
                const auto k_VerifyPlan = PlanFile::Create(*verifyPlanText);
                if (!k_VerifyPlan)
                {
                    return std::unexpected(k_VerifyPlan.error());
                }
                const auto k_CacheRoot = m_CustomCache ? m_CustomCacheRoot : (m_Root / ".agni" / "compiler");
                const auto k_VerifyEntry2026 = [&](const Fs::path& verifyPath,
                                                   const PlanFile& verifyPlan) -> std::expected<void, Project::Error>
                {
                    const std::vector<std::string> k_VerifyCmd{k_CompilerRes->string(),
                                                               "check",
                                                               verifyPath.string(),
                                                               "--source-plan",
                                                               verifyPlan.Path().string(),
                                                               "--cache-root",
                                                               k_CacheRoot.string(),
                                                               "--target",
                                                               m_Selected.m_Name,
                                                               "--language=2026",
                                                               "--format",
                                                               "json",
                                                               "--diagnostics-version",
                                                               "1.2"};
                    auto verifyRes =
                        Agni::TryCaptureProcess(k_VerifyCmd, SIZE_MAX, false, 0, nullptr, nullptr, &m_DiagEnvironment);
                    if (!verifyRes)
                    {
                        return std::unexpected(Project::Error("PKG0002", verifyRes.error()));
                    }
                    const auto k_VerifyOutcome = Agni::Protocol::TryParseJson(verifyRes->m_Out);
                    if (!k_VerifyOutcome.m_Value)
                    {
                        return std::unexpected(
                            Project::Error("PKG0011", "post-apply 2026 check failed: invalid report"));
                    }
                    const auto* status = k_VerifyOutcome.m_Value->StringAt("status");
                    if (!status || *status != "success")
                    {
                        return std::unexpected(
                            Project::Error("PKG0011", "post-apply verification under --language=2026 failed"));
                    }
                    return {};
                };
                if (const auto k_Ok = k_VerifyEntry2026(entryPkg.m_Entry, *k_VerifyPlan); !k_Ok)
                {
                    return std::unexpected(k_Ok.error());
                }
                for (const auto& target : extraEntriesToVerify)
                {
                    if (target.m_VerifyPlanText.empty())
                    {
                        continue;
                    }
                    const auto k_ExtraVerifyPlan = PlanFile::Create(target.m_VerifyPlanText);
                    if (!k_ExtraVerifyPlan)
                    {
                        return std::unexpected(k_ExtraVerifyPlan.error());
                    }
                    if (const auto k_Ok = k_VerifyEntry2026(target.m_Entry, *k_ExtraVerifyPlan); !k_Ok)
                    {
                        return std::unexpected(k_Ok.error());
                    }
                }
            }
            report.m_Migration.m_VerifiedEmptySecondDiff = plannedOoFiles.empty() || !k_InStdRoot;
        }

        report.m_Migration.m_Active = true;
        report.m_Migration.m_MigrateTarget = migrateTarget;
        report.m_Migration.m_DryRun = k_DryRun;
        report.m_Migration.m_FilesChanged = plannedOoFiles.size();
        report.m_Migration.m_EditsApplied = totalOoEdits;
        report.m_Migration.m_UnifiedDiff = std::move(combinedOoDiff);
        report.m_Migration.m_Deferred = std::move(preservedExceptions);

        if (!report.m_Json)
        {
            report.m_Compiler.reset();
            if (!report.m_Quiet)
            {
                const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
                if (k_DryRun)
                {
                    std::cerr << k_P.m_CyanBold << "Dry run (--migrate oo-syntax):" << k_P.m_Reset << " would apply "
                              << totalOoEdits << " edit(s) in " << plannedOoFiles.size() << " file(s)\n";
                }
                else if (totalOoEdits > 0)
                {
                    std::cerr << k_P.m_GreenBold << "Migrated (--migrate oo-syntax):" << k_P.m_Reset << " applied "
                              << totalOoEdits << " edit(s) in " << plannedOoFiles.size() << " file(s)\n";
                }
                else
                {
                    std::cerr << "No mechanical migration fixes needed for oo-syntax\n";
                }
                if (!report.m_Migration.m_Deferred.empty())
                {
                    std::cerr << k_P.m_YellowBold << "Preserved exceptions (" << report.m_Migration.m_Deferred.size()
                              << "):" << k_P.m_Reset << '\n';
                    for (const auto& item : report.m_Migration.m_Deferred)
                    {
                        std::cerr << "  " << item.m_File << ':' << item.m_Line << ':' << item.m_Column << " ["
                                  << item.m_Rule << "] " << item.m_Message << '\n';
                    }
                }
            }
        }
        report.Emit(0);
        return 0;
    }
    Agni::Protocol::Json parsed;
    std::error_code ec;
    if (!diagnosticsJsonPath.empty())
    {
        const auto k_AbsDiagRes = Fs::absolute(diagnosticsJsonPath, ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot resolve diagnostics json path"));
        }
        const auto k_AbsDiag = k_AbsDiagRes.lexically_normal();
        const auto k_Read = Agni::ReadBounded(k_AbsDiag, Agni::SourceSizeLimit());
        if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot read diagnostics json: " + k_AbsDiag.string()));
        }
        auto outcome = Agni::Protocol::TryParseJson(k_Read.m_Text);
        if (!outcome.m_Value)
        {
            return std::unexpected(Project::Error("PKG0002", outcome.m_Error));
        }
        parsed = std::move(*outcome.m_Value);
    }
    else
    {
        auto checked = Check(m_Graph, m_FeatureSets, "1.2");
        if (!checked)
        {
            return std::unexpected(checked.error());
        }
        report.m_Compiler = std::move(*checked);
        auto outcome = Agni::Protocol::TryParseJson(report.m_Compiler->m_Out);
        if (!outcome.m_Value)
        {
            return std::unexpected(Project::Error("PKG0002", outcome.m_Error));
        }
        parsed = std::move(*outcome.m_Value);
    }
    const auto* diagnostics = parsed.Get("diagnostics");
    if (!diagnostics || !diagnostics->IsArray())
    {
        if (!report.m_Json)
        {
            report.m_Compiler.reset();
        }
        report.Emit(1, "PKG0002", "invalid compiler diagnostics JSON output");
        return 1;
    }

    const auto k_NormRoot = Fs::weakly_canonical(m_Root, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
    }
    const auto k_NormRootRawRes = Fs::absolute(m_Root, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
    }
    const auto k_NormRootRaw = k_NormRootRawRes.lexically_normal();
    const auto k_ExcludedRoots = DependencyRoots(m_Graph, k_NormRoot);
    auto planRes =
        CollectMigrationDiagnostics(*diagnostics, m_Root, k_NormRoot, k_NormRootRaw, k_ExcludedRoots, migrateTarget);
    if (!planRes)
    {
        return std::unexpected(planRes.error());
    }
    auto plan = std::move(*planRes);

    struct PlannedFile
    {
        Fs::path m_FilePath;
        std::string m_RelPath;
        std::string m_OriginalSha256;
        std::string m_Updated;
        std::string m_Diff;
        std::size_t m_EditCount = 0;
    };
    std::vector<PlannedFile> plannedFiles;
    std::size_t totalEdits = 0;
    std::string combinedDiff;

    for (auto& [k_FilePath, edits] : plan.m_ByFile)
    {
        const auto& relStr = plan.m_RelNames[k_FilePath];
        const auto k_Read = Agni::ReadBounded(k_FilePath, Agni::SourceSizeLimit());
        if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot read fix target source: " + relStr));
        }
        const std::string& text = k_Read.m_Text;
        const std::string k_FileSha = Agni::Sha256Hex(text);

        for (const auto& e : edits)
        {
            if (e.m_OriginalSha256.empty() || e.m_OriginalSha256 != k_FileSha)
            {
                std::string msg = "stale diagnostic edit for ";
                msg += relStr;
                msg += ':';
                msg += std::to_string(e.m_Line);
                msg += ':';
                msg += std::to_string(e.m_Column);
                msg += " [";
                msg += EditLabel(e);
                msg += "]: expected sha256 ";
                msg +=
                    e.m_OriginalSha256.empty() ? std::string_view("<missing>") : std::string_view(e.m_OriginalSha256);
                msg += ", found ";
                msg += k_FileSha;
                return std::unexpected(Project::Error("PKG0011", msg));
            }
            if (e.m_End > text.size() || e.m_Start > e.m_End)
            {
                return std::unexpected(
                    Project::Error("PKG0011", "out-of-range diagnostic edit in " + relStr + " [" + EditLabel(e) + "]"));
            }
        }

        std::sort(edits.begin(), edits.end(),
                  [](const FixEdit& a, const FixEdit& b)
                  {
                      return std::tie(a.m_Start, a.m_End, a.m_FixId, a.m_EditIndex) <
                             std::tie(b.m_Start, b.m_End, b.m_FixId, b.m_EditIndex);
                  });
        if (const auto k_Ok = RejectOverlappingFixes(edits, relStr); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        auto expanded = edits;
        ApplyEmptyLineExpansion(text, expanded);
        if (const auto k_Ok = RejectOverlappingFixes(expanded, relStr); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        std::string updated = ApplyEditsInMemory(text, expanded);
        if (updated != text)
        {
            std::string diff = BuildUnifiedDiff(relStr, text, updated);
            totalEdits += expanded.size();
            combinedDiff += diff;
            plannedFiles.push_back(
                {k_FilePath, relStr, k_FileSha, std::move(updated), std::move(diff), expanded.size()});
        }
    }

    if (!k_DryRun)
    {
        std::vector<PlannedReplacement> fileReplacements;
        fileReplacements.reserve(plannedFiles.size());
        for (const auto& pf : plannedFiles)
        {
            fileReplacements.push_back({pf.m_FilePath, pf.m_RelPath, pf.m_OriginalSha256, pf.m_Updated});
        }
        if (const auto k_Ok = CommitPlannedReplacements(fileReplacements); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        if (diagnosticsJsonPath.empty())
        {
            if (!plannedFiles.empty())
            {
                auto recheck = Check(m_Graph, m_FeatureSets, "1.2");
                if (!recheck)
                {
                    return std::unexpected(recheck.error());
                }
                const auto k_RecheckOutcome = Agni::Protocol::TryParseJson(recheck->m_Out);
                if (!k_RecheckOutcome.m_Value)
                {
                    return std::unexpected(Project::Error("PKG0002", k_RecheckOutcome.m_Error));
                }
                const auto& recheckParsed = *k_RecheckOutcome.m_Value;
                const auto* recheckDiags = recheckParsed.Get("diagnostics");
                if (!recheckDiags || !recheckDiags->IsArray())
                {
                    return std::unexpected(
                        Project::Error("PKG0011", "post-apply verification failed: invalid compiler report"));
                }
                const auto k_SecondPlan = CollectMigrationDiagnostics(*recheckDiags, m_Root, k_NormRoot, k_NormRootRaw,
                                                                      k_ExcludedRoots, migrateTarget);
                if (!k_SecondPlan)
                {
                    return std::unexpected(k_SecondPlan.error());
                }
                if (!k_SecondPlan->m_ByFile.empty())
                {
                    return std::unexpected(Project::Error(
                        "PKG0011",
                        "post-apply verification failed: " + std::to_string(k_SecondPlan->m_MachineFixGroups) +
                            " mechanical fix(es) remain after apply"));
                }
                plan.m_Deferred = k_SecondPlan->m_Deferred;
            }
            report.m_Migration.m_VerifiedEmptySecondDiff = true;
        }
    }

    report.m_Migration.m_Active = true;
    report.m_Migration.m_MigrateTarget = migrateTarget;
    report.m_Migration.m_DryRun = k_DryRun;
    report.m_Migration.m_FilesChanged = plannedFiles.size();
    report.m_Migration.m_EditsApplied = totalEdits;
    report.m_Migration.m_UnifiedDiff = std::move(combinedDiff);
    report.m_Migration.m_Deferred = std::move(plan.m_Deferred);

    if (!report.m_Json)
    {
        report.m_Compiler.reset();
        if (!report.m_Quiet)
        {
            const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
            if (k_DryRun)
            {
                std::cerr << k_P.m_CyanBold << "Dry run (--migrate " << migrateTarget << "):" << k_P.m_Reset
                          << " would apply " << totalEdits << " edit(s) in " << plannedFiles.size() << " file(s)\n";
            }
            else if (totalEdits > 0)
            {
                std::cerr << k_P.m_GreenBold << "Migrated (--migrate " << migrateTarget << "):" << k_P.m_Reset
                          << " applied " << totalEdits << " edit(s) in " << plannedFiles.size() << " file(s)\n";
            }
            else
            {
                std::cerr << "No mechanical migration fixes needed for " << migrateTarget << '\n';
            }
            if (!report.m_Migration.m_Deferred.empty())
            {
                std::cerr << k_P.m_YellowBold << "Deferred manual review items ("
                          << report.m_Migration.m_Deferred.size() << "):" << k_P.m_Reset << '\n';
                for (const auto& item : report.m_Migration.m_Deferred)
                {
                    const std::string k_Tag = item.m_Rule.empty() ? item.m_Code : (item.m_Code + "/" + item.m_Rule);
                    std::cerr << "  " << item.m_File << ':' << item.m_Line << ':' << item.m_Column << " [" << k_Tag
                              << "] -> see " << item.m_Guide << '\n';
                }
            }
        }
    }
    report.Emit(0);
    return 0;
}
auto FixRequest::RunFix(bool dryRun, const std::set<std::string>& codeFilters, bool includeTests,
                        const std::vector<Project::Graph>& testGraphs, const Project::FeatureSets& testFeatureSets,
                        ProjectReport& report) const -> std::expected<int, Project::Error>
{
    std::error_code ec;
    const auto k_NormRoot = Fs::weakly_canonical(m_Root, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
    }
    const auto k_NormRootRawRes = Fs::absolute(m_Root, ec);
    if (ec)
    {
        return std::unexpected(Project::Error("PKG0002", "cannot resolve project root"));
    }
    const auto k_NormRootRaw = k_NormRootRawRes.lexically_normal();
    const auto k_ExcludedRoots = DependencyRoots(m_Graph, k_NormRoot);
    std::map<Fs::path, std::vector<FixEdit>> byFile;
    const auto k_CollectFromCheck = [&](const Agni::ProcessOutput& checked) -> std::expected<bool, Project::Error>
    {
        report.m_Compiler = checked;
        const auto k_ParsedOutcome = Agni::Protocol::TryParseJson(checked.m_Out);
        if (!k_ParsedOutcome.m_Value)
        {
            return std::unexpected(Project::Error("PKG0002", k_ParsedOutcome.m_Error));
        }
        const auto& parsed = *k_ParsedOutcome.m_Value;
        const auto* status = parsed.StringAt("status");
        const auto* diagnostics = parsed.Get("diagnostics");
        // Strict findings still carry the same machine-applicable edits. Never
        // continue after a compiler, configuration or exception error.
        const bool k_OnlyLints =
            status && *status == "error" && diagnostics && diagnostics->IsArray() && !diagnostics->Items().empty() &&
            std::all_of(diagnostics->Items().begin(), diagnostics->Items().end(),
                        [](const auto& d)
                        {
                            const auto* severity = d.StringAt("severity");
                            const auto* code = d.StringAt("code");
                            return severity && code && (*severity != "error" || !Agni::LintRuleName(*code).empty());
                        });
        if (!status || (*status != "success" && !k_OnlyLints) || !diagnostics || !diagnostics->IsArray())
        {
            if (!report.m_Json && diagnostics && diagnostics->IsArray())
            {
                const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
                for (const auto& diag : diagnostics->Items())
                {
                    const auto* sev = diag.StringAt("severity");
                    if (!sev || *sev != "error")
                    {
                        continue;
                    }
                    const auto* code = diag.StringAt("code");
                    const auto* msg = diag.StringAt("message");
                    const auto* span = diag.Get("primary_span");
                    const auto* file = span ? span->StringAt("file") : nullptr;
                    const auto k_Line = span ? span->IntegerAt("start_line").value_or(0) : 0;
                    const auto k_Col = span ? span->IntegerAt("start_column").value_or(0) : 0;
                    std::cerr << (file ? *file : std::string()) << ':' << k_Line << ':' << k_Col << ": "
                              << k_P.m_RedBold << "error " << (code ? *code : std::string()) << k_P.m_Reset << ": "
                              << (msg ? *msg : std::string()) << '\n';
                }
            }
            if (!report.m_Json)
            {
                report.m_Compiler.reset();
            }
            report.Emit(1, "PKG0010", "cannot apply fixes while compilation errors exist");
            return false;
        }
        for (const auto& diag : diagnostics->Items())
        {
            const auto k_Code = diag.StringAt("code") ? *diag.StringAt("code") : std::string();
            if (!codeFilters.empty() && !codeFilters.contains(k_Code))
            {
                continue;
            }
            const auto* fixes = diag.Get("fixes");
            if (!fixes || !fixes->IsArray())
            {
                continue;
            }
            const auto k_Msg = diag.StringAt("message") ? *diag.StringAt("message") : std::string();
            const auto* primarySpan = diag.Get("primary_span");
            const std::size_t k_PrimaryLine =
                static_cast<std::size_t>(primarySpan ? primarySpan->IntegerAt("start_line").value_or(0) : 0);
            const std::size_t k_PrimaryCol =
                static_cast<std::size_t>(primarySpan ? primarySpan->IntegerAt("start_column").value_or(0) : 0);
            for (const auto& fix : fixes->Items())
            {
                const auto* applicability = fix.StringAt("applicability");
                if (!applicability || *applicability != "machine_applicable")
                {
                    continue;
                }
                const auto* editList = fix.Get("edits");
                if (!editList || !editList->IsArray())
                {
                    continue;
                }
                for (const auto& edit : editList->Items())
                {
                    const auto* file = edit.StringAt("file");
                    const auto* repl = edit.StringAt("replacement");
                    const auto* origSha = edit.StringAt("original_sha256");
                    const auto k_Start = edit.IntegerAt("start_byte");
                    const auto k_End = edit.IntegerAt("end_byte");
                    if (!file || !repl || !k_Start || !k_End || *k_Start < 0 || *k_End < *k_Start)
                    {
                        continue;
                    }
                    const auto k_Resolved =
                        ResolveFixTargetPath(m_Root, k_NormRootRaw, k_NormRoot, k_ExcludedRoots, *file);
                    if (!k_Resolved)
                    {
                        return std::unexpected(k_Resolved.error());
                    }
                    if (!*k_Resolved)
                    {
                        continue;
                    }
                    byFile[(*k_Resolved)->first].push_back({static_cast<std::size_t>(*k_Start),
                                                            static_cast<std::size_t>(*k_End),
                                                            k_PrimaryLine,
                                                            k_PrimaryCol,
                                                            *repl,
                                                            origSha ? *origSha : std::string(),
                                                            k_Code,
                                                            k_Msg,
                                                            {},
                                                            {},
                                                            0,
                                                            0});
                }
            }
        }
        return true;
    };

    const auto k_Checked = Check(m_Graph, m_FeatureSets, "1.1", includeTests);
    if (!k_Checked)
    {
        return std::unexpected(k_Checked.error());
    }
    const auto k_Collected = k_CollectFromCheck(*k_Checked);
    if (!k_Collected)
    {
        return std::unexpected(k_Collected.error());
    }
    if (!*k_Collected)
    {
        return 1;
    }
    if (includeTests)
    {
        for (const auto& testGraph : testGraphs)
        {
            const auto k_TestChecked = Check(testGraph, testFeatureSets, "1.1");
            if (!k_TestChecked)
            {
                return std::unexpected(k_TestChecked.error());
            }
            const auto k_TestCollected = k_CollectFromCheck(*k_TestChecked);
            if (!k_TestCollected)
            {
                return std::unexpected(k_TestCollected.error());
            }
            if (!*k_TestCollected)
            {
                return 1;
            }
        }
    }

    // Validate the complete edit set before replacing even the first source.
    std::vector<PlannedReplacement> replacements;
    std::size_t totalFixes = 0;
    std::size_t modifiedFiles = 0;
    const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
    for (auto& [k_FilePath, edits] : byFile)
    {
        const auto k_RelStr = k_FilePath.lexically_relative(k_NormRoot).generic_string();
        const auto k_Read = Agni::ReadBounded(k_FilePath, Agni::SourceSizeLimit());
        if (k_Read.m_Status != Agni::BoundedRead::Status::Ok)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot read fix target source: " + k_RelStr));
        }
        const std::string& text = k_Read.m_Text;
        const std::string k_FileSha = Agni::Sha256Hex(text);
        std::sort(edits.begin(), edits.end(),
                  [](const FixEdit& a, const FixEdit& b)
                  {
                      return std::tie(a.m_Start, a.m_End, a.m_Replacement, a.m_Code) <
                             std::tie(b.m_Start, b.m_End, b.m_Replacement, b.m_Code);
                  });
        edits.erase(std::unique(edits.begin(), edits.end(),
                                [](const FixEdit& a, const FixEdit& b)
                                {
                                    return a.m_Start == b.m_Start && a.m_End == b.m_End &&
                                           a.m_Replacement == b.m_Replacement && a.m_Code == b.m_Code &&
                                           a.m_OriginalSha256 == b.m_OriginalSha256;
                                }),
                    edits.end());
        for (const auto& edit : edits)
        {
            if ((!edit.m_OriginalSha256.empty() && edit.m_OriginalSha256 != k_FileSha) || edit.m_End > text.size() ||
                edit.m_Start > edit.m_End)
            {
                return std::unexpected(
                    Project::Error("PKG0011", "stale or out-of-bounds edit in " + k_RelStr + ": " + EditLabel(edit)));
            }
        }
        if (const auto k_Ok = RejectOverlappingFixes(edits, k_RelStr); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        ApplyEmptyLineExpansion(text, edits);
        if (const auto k_Ok = RejectOverlappingFixes(edits, k_RelStr); !k_Ok)
        {
            return std::unexpected(k_Ok.error());
        }
        std::string updated = ApplyEditsInMemory(text, edits);
        if (updated != text)
        {
            totalFixes += edits.size();
            ++modifiedFiles;
            if (dryRun)
            {
                if (!report.m_Json && !report.m_Quiet)
                {
                    for (const auto& e : edits)
                    {
                        std::cerr << k_P.m_CyanBold << "would fix" << k_P.m_Reset << ' ' << k_RelStr << ':' << e.m_Line
                                  << ':' << e.m_Column << ": [" << e.m_Code << "] " << e.m_Message << '\n';
                    }
                }
            }
            else
            {
                replacements.push_back({k_FilePath, k_RelStr, k_FileSha, std::move(updated)});
            }
        }
    }

    if (const auto k_Ok = CommitPlannedReplacements(replacements); !k_Ok)
    {
        return std::unexpected(k_Ok.error());
    }
    if (!report.m_Json)
    {
        report.m_Compiler.reset();
        if (!report.m_Quiet)
        {
            if (dryRun)
            {
                std::cerr << k_P.m_CyanBold << "Dry run:" << k_P.m_Reset << " would apply " << totalFixes
                          << " fix(es) in " << modifiedFiles << " file(s)\n";
            }
            else if (totalFixes > 0)
            {
                std::cerr << k_P.m_GreenBold << "Fixed" << k_P.m_Reset << ' ' << totalFixes << " issue(s) in "
                          << modifiedFiles << " file(s)\n";
            }
            else
            {
                std::cerr << "No fixable issues found\n";
            }
        }
    }
    report.Emit(0);
    return 0;
}

} // namespace Agni::Cli
