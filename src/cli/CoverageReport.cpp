#include "cli/CoverageReport.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iomanip>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "NativeTools.hpp"
#include "package/Error.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "support/json_escape/JsonEscape.hpp"

namespace Agni::Cli
{
namespace
{
namespace Fs = std::filesystem;
namespace Cp = Agni::Project;

constexpr size_t k_MaxCovExportBytes = size_t{64} * size_t{1024} * size_t{1024};

auto NormalizeSlashes(std::string s) -> std::string
{
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

auto AsciiLower(std::string s) -> std::string
{
    for (char& ch : s)
    {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

auto FormatPercent(double pct) -> std::string
{
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1) << pct;
    return oss.str();
}

auto ShouldSkipRelativePath(std::string_view relGeneric) -> bool
{
    if (relGeneric.empty() || relGeneric == "<stdin>")
    {
        return true;
    }
    const std::string k_Lower = AsciiLower(std::string(relGeneric));
    return k_Lower.starts_with(".agni/") || k_Lower.find("/.agni/") != std::string::npos ||
           k_Lower.starts_with("_agni_test_bundle/") || k_Lower.find("/_agni_test_bundle/") != std::string::npos ||
           k_Lower.starts_with("std/") || k_Lower.starts_with("runtime/");
}

auto RelativizeToPackage(const Fs::path& filePath, const Fs::path& canonRoot, const std::string& canonRootGeneric)
    -> std::pair<bool, std::string>
{
    std::error_code ec;
    const Fs::path k_CanonFile = Fs::weakly_canonical(filePath, ec);
    const std::string k_FileGeneric =
        NormalizeSlashes((ec ? filePath.lexically_normal() : k_CanonFile).generic_string());
    if (k_FileGeneric.empty() || k_FileGeneric == "<stdin>")
    {
        return {false, {}};
    }
    if (canonRoot.empty())
    {
        if (ShouldSkipRelativePath(k_FileGeneric))
        {
            return {false, {}};
        }
        return {true, k_FileGeneric};
    }
#ifdef _WIN32
    const std::string k_FileLower = AsciiLower(k_FileGeneric);
    const std::string k_RootLower = AsciiLower(canonRootGeneric);
    const std::string_view k_FileCmp = k_FileLower;
    const std::string_view k_RootCmp = k_RootLower;
#else
    const std::string_view k_FileCmp = k_FileGeneric;
    const std::string_view k_RootCmp = canonRootGeneric;
#endif
    const std::string k_Prefix = k_RootCmp.ends_with('/') ? std::string(k_RootCmp) : (std::string(k_RootCmp) + '/');
    std::string relPath;
    if (k_FileCmp.starts_with(k_Prefix))
    {
        relPath = k_FileGeneric.substr(k_Prefix.size());
    }
    else if (!filePath.is_absolute())
    {
        relPath = k_FileGeneric;
    }
    else
    {
        return {false, {}};
    }
    if (ShouldSkipRelativePath(relPath))
    {
        return {false, {}};
    }
    return {true, std::move(relPath)};
}

auto ParseLlvmCovJson(std::string_view jsonText, const Fs::path& packageRoot, CoverageSummary& out)
    -> std::expected<void, Cp::Error>
{
    Agni::Protocol::JsonLimits limits;
    limits.m_MaxString = k_MaxCovExportBytes;
    limits.m_MaxArray = 1000000u;
    limits.m_MaxMembers = 4096u;
    limits.m_MaxNodes = 5000000u;
    const auto k_Parsed = Agni::Protocol::TryParseJson(jsonText, limits);
    if (!k_Parsed.m_Value)
    {
        return std::unexpected(Cp::Error("PKG0010", "failed to parse llvm-cov JSON output: " + k_Parsed.m_Error));
    }
    const auto* dataArr = k_Parsed.m_Value->Get("data");
    if (dataArr == nullptr || !dataArr->IsArray() || dataArr->Items().empty())
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-cov JSON output missing data[0]"));
    }
    const auto* filesArr = dataArr->Items()[0].Get("files");
    if (filesArr == nullptr || !filesArr->IsArray())
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-cov JSON output missing data[0].files"));
    }

    std::error_code rootEc;
    const Fs::path k_CanonRoot = packageRoot.empty() ? Fs::path{} : Fs::weakly_canonical(packageRoot, rootEc);
    const std::string k_CanonRootGeneric =
        k_CanonRoot.empty() ? std::string{} : NormalizeSlashes(k_CanonRoot.generic_string());

    for (const auto& fileObj : filesArr->Items())
    {
        if (!fileObj.IsObject())
        {
            continue;
        }
        const std::string* filenamePtr = fileObj.StringAt("filename");
        if (filenamePtr == nullptr || filenamePtr->empty())
        {
            continue;
        }
        const auto [k_Keep, k_DisplayPath] =
            RelativizeToPackage(Fs::path(*filenamePtr), k_CanonRoot, k_CanonRootGeneric);
        if (!k_Keep)
        {
            continue;
        }

        std::map<uint32_t, CoverageLineEntry> lineMap;
        std::vector<CoverageBranchEntry> branchList;

        if (const auto* segs = fileObj.Get("segments"); segs != nullptr && segs->IsArray())
        {
            uint32_t prevLine = 0u;
            uint64_t prevCount = 0u;
            bool prevHasCount = false;
            bool prevIsGap = false;
            for (const auto& seg : segs->Items())
            {
                if (!seg.IsArray() || seg.Items().size() < 6u)
                {
                    continue;
                }
                const auto k_LineOpt = seg.Items()[0].Integer();
                const auto k_CountOpt = seg.Items()[2].Integer();
                if (!k_LineOpt || !k_CountOpt || *k_LineOpt <= 0)
                {
                    continue;
                }
                const uint32_t k_Line = static_cast<uint32_t>(*k_LineOpt);
                const uint64_t k_Count = *k_CountOpt > 0 ? static_cast<uint64_t>(*k_CountOpt) : 0u;
                const bool k_HasCount = seg.Items()[3].AsBoolean();
                const bool k_IsRegionEntry = seg.Items()[4].AsBoolean();
                const bool k_IsGap = seg.Items()[5].AsBoolean();

                if (prevHasCount && !prevIsGap && prevLine > 0u && k_Line > prevLine + 1u)
                {
                    for (uint32_t mid = prevLine + 1u; mid < k_Line; ++mid)
                    {
                        auto& entry = lineMap[mid];
                        entry.m_Line = mid;
                        entry.m_Hits = std::max(entry.m_Hits, prevCount);
                    }
                }
                if (k_HasCount && k_IsRegionEntry && !k_IsGap)
                {
                    auto& entry = lineMap[k_Line];
                    entry.m_Line = k_Line;
                    entry.m_Hits = std::max(entry.m_Hits, k_Count);
                }
                else if (prevHasCount && !prevIsGap && prevLine > 0u && k_Line > prevLine)
                {
                    auto& entry = lineMap[k_Line];
                    entry.m_Line = k_Line;
                    entry.m_Hits = std::max(entry.m_Hits, prevCount);
                }

                prevLine = k_Line;
                prevCount = k_Count;
                prevHasCount = k_HasCount;
                prevIsGap = k_IsGap;
            }
        }

        if (const auto* branches = fileObj.Get("branches"); branches != nullptr && branches->IsArray())
        {
            for (const auto& br : branches->Items())
            {
                if (!br.IsArray() || br.Items().size() < 6u)
                {
                    continue;
                }
                const auto k_LineOpt = br.Items()[0].Integer();
                const auto k_TrueOpt = br.Items()[4].Integer();
                const auto k_FalseOpt = br.Items()[5].Integer();
                if (!k_LineOpt || !k_TrueOpt || !k_FalseOpt || *k_LineOpt <= 0)
                {
                    continue;
                }
                const uint32_t k_Line = static_cast<uint32_t>(*k_LineOpt);
                const uint64_t k_TrueHits = *k_TrueOpt > 0 ? static_cast<uint64_t>(*k_TrueOpt) : 0u;
                const uint64_t k_FalseHits = *k_FalseOpt > 0 ? static_cast<uint64_t>(*k_FalseOpt) : 0u;
                auto& entry = lineMap[k_Line];
                entry.m_Line = k_Line;
                entry.m_BranchTotal += 2u;
                entry.m_BranchCovered += (k_TrueHits > 0u ? 1u : 0u) + (k_FalseHits > 0u ? 1u : 0u);
                branchList.push_back({k_Line, k_TrueHits, k_FalseHits});
            }
        }

        CoverageFileEntry fileEntry;
        fileEntry.m_Path = k_DisplayPath;
        fileEntry.m_Branches = std::move(branchList);
        fileEntry.m_Lines.reserve(lineMap.size());
        for (const auto& [k_LineNum, k_LineEntry] : lineMap)
        {
            (void)k_LineNum;
            ++fileEntry.m_LinesTotal;
            if (k_LineEntry.m_Hits > 0u)
            {
                ++fileEntry.m_LinesCovered;
            }
            fileEntry.m_BranchesTotal += k_LineEntry.m_BranchTotal;
            fileEntry.m_BranchesCovered += k_LineEntry.m_BranchCovered;
            fileEntry.m_Lines.push_back(k_LineEntry);
        }
        fileEntry.m_LinePct =
            fileEntry.m_LinesTotal > 0u
                ? (100.0 * static_cast<double>(fileEntry.m_LinesCovered) / static_cast<double>(fileEntry.m_LinesTotal))
                : 100.0;
        fileEntry.m_BranchPct = fileEntry.m_BranchesTotal > 0u
                                    ? (100.0 * static_cast<double>(fileEntry.m_BranchesCovered) /
                                       static_cast<double>(fileEntry.m_BranchesTotal))
                                    : 100.0;
        out.m_TotalLines += fileEntry.m_LinesTotal;
        out.m_TotalLinesCovered += fileEntry.m_LinesCovered;
        out.m_TotalBranches += fileEntry.m_BranchesTotal;
        out.m_TotalBranchesCovered += fileEntry.m_BranchesCovered;
        out.m_Files.push_back(std::move(fileEntry));
    }

    std::sort(out.m_Files.begin(), out.m_Files.end(),
              [](const CoverageFileEntry& a, const CoverageFileEntry& b)
              {
                  return a.m_Path < b.m_Path;
              });
    out.m_TotalLinePct =
        out.m_TotalLines > 0u
            ? (100.0 * static_cast<double>(out.m_TotalLinesCovered) / static_cast<double>(out.m_TotalLines))
            : 100.0;
    out.m_TotalBranchPct =
        out.m_TotalBranches > 0u
            ? (100.0 * static_cast<double>(out.m_TotalBranchesCovered) / static_cast<double>(out.m_TotalBranches))
            : 100.0;
    return {};
}
} // namespace

auto PrepareCoverageDir(const Fs::path& profrawDir) -> std::expected<void, Cp::Error>
{
    std::error_code ec;
    Fs::create_directories(profrawDir, ec);
    if (ec)
    {
        return std::unexpected(Cp::Error("PKG0002", "cannot create coverage directory: " + ec.message()));
    }
    for (Fs::directory_iterator it(profrawDir, ec), end; !ec && it != end; it.increment(ec))
    {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc))
        {
            continue;
        }
        const std::string k_Name = it->path().filename().string();
        if (k_Name.ends_with(".profraw") || k_Name == "merged.profdata" || k_Name == "profraw.list")
        {
            std::error_code rmEc;
            Fs::remove(it->path(), rmEc);
        }
    }
    return {};
}

auto CollectCoverageReport(const Fs::path& profrawDir, const std::vector<Fs::path>& binaries,
                           const Fs::path& packageRoot) -> std::expected<CoverageSummary, Cp::Error>
{
    const Fs::path k_ProfDataTool = Agni::NativeTools::ProfData();
    if (k_ProfDataTool.empty())
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-profdata not found; install LLVM or set AGNI_LLVM_PROFDATA"));
    }
    const Fs::path k_LlvmCovTool = Agni::NativeTools::LlvmCov();
    if (k_LlvmCovTool.empty())
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-cov not found; install LLVM or set AGNI_LLVM_COV"));
    }

    std::vector<Fs::path> profrawFiles;
    std::error_code ec;
    if (Fs::is_directory(profrawDir, ec))
    {
        for (Fs::directory_iterator it(profrawDir, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code stEc;
            if (it->is_regular_file(stEc) && it->path().extension() == ".profraw")
            {
                profrawFiles.push_back(it->path());
            }
        }
    }
    std::sort(profrawFiles.begin(), profrawFiles.end());
    if (profrawFiles.empty())
    {
        return std::unexpected(
            Cp::Error("PKG0010", "coverage run produced no .profraw files in " + profrawDir.string()));
    }

    std::set<std::string> seenBins;
    std::vector<Fs::path> liveBins;
    for (const auto& bin : binaries)
    {
        std::error_code binEc;
        if (bin.empty() || !Fs::is_regular_file(bin, binEc) || binEc)
        {
            continue;
        }
        const std::string k_Key = bin.lexically_normal().string();
        if (seenBins.insert(k_Key).second)
        {
            liveBins.push_back(bin);
        }
    }
    if (liveBins.empty())
    {
        return std::unexpected(Cp::Error("PKG0010", "coverage run produced no instrumented test binaries"));
    }

    // Use --input-files to stay safely below Windows command-line limits.
    const Fs::path k_ListPath = profrawDir / "profraw.list";
    std::string listContent;
    for (const auto& p : profrawFiles)
    {
        listContent += p.string();
        listContent += '\n';
    }
    if (const auto k_Wr = Agni::TryReplaceFileContents(k_ListPath, listContent); !k_Wr)
    {
        return std::unexpected(Cp::Error("PKG0010", "failed to write profraw list: " + k_Wr.error()));
    }

    const Fs::path k_MergedPath = profrawDir / "merged.profdata";
    const std::vector<std::string> k_MergeArgv = {
        k_ProfDataTool.string(), "merge", "-sparse", "--input-files=" + k_ListPath.string(), "-o",
        k_MergedPath.string()};
    const auto k_MergeRes = Agni::TryCaptureProcess(k_MergeArgv, size_t{4} * size_t{1024} * size_t{1024});
    if (!k_MergeRes)
    {
        return std::unexpected(Cp::Error("PKG0010", "failed to run llvm-profdata: " + k_MergeRes.error()));
    }
    if (k_MergeRes->m_ExitCode != 0)
    {
        return std::unexpected(
            Cp::Error("PKG0010", "llvm-profdata merge failed: " +
                                     (k_MergeRes->m_Err.empty() ? k_MergeRes->m_Out : k_MergeRes->m_Err)));
    }

    std::vector<std::string> covArgv = {k_LlvmCovTool.string(), "export", "--format=text",
                                        "--instr-profile=" + k_MergedPath.string(), liveBins[0].string()};
    for (size_t i = 1u; i < liveBins.size(); ++i)
    {
        covArgv.emplace_back("--object");
        covArgv.push_back(liveBins[i].string());
    }
    const auto k_CovRes = Agni::TryCaptureProcess(covArgv, k_MaxCovExportBytes);
    if (!k_CovRes)
    {
        return std::unexpected(Cp::Error("PKG0010", "failed to run llvm-cov: " + k_CovRes.error()));
    }
    if (k_CovRes->m_ExitCode != 0)
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-cov export failed: " +
                                                        (k_CovRes->m_Err.empty() ? k_CovRes->m_Out : k_CovRes->m_Err)));
    }
    if (k_CovRes->m_Truncated)
    {
        return std::unexpected(Cp::Error("PKG0010", "llvm-cov export output exceeded 64 MiB limit"));
    }

    CoverageSummary summary;
    if (const auto k_ParseRes = ParseLlvmCovJson(k_CovRes->m_Out, packageRoot, summary); !k_ParseRes)
    {
        return std::unexpected(k_ParseRes.error());
    }
    return summary;
}

auto FormatCoverageJsonFields(const CoverageSummary& summary) -> std::string
{
    std::string out = "\"files\":[";
    for (size_t fi = 0u; fi < summary.m_Files.size(); ++fi)
    {
        if (fi > 0u)
        {
            out += ',';
        }
        const auto& f = summary.m_Files[fi];
        out += "{\"path\":" + Agni::Support::JsonString(f.m_Path) + ",\"lines\":[";
        for (size_t li = 0u; li < f.m_Lines.size(); ++li)
        {
            if (li > 0u)
            {
                out += ',';
            }
            const auto& ln = f.m_Lines[li];
            out += "{\"line\":" + std::to_string(ln.m_Line) + ",\"hits\":" + std::to_string(ln.m_Hits) +
                   ",\"branch_covered\":" + std::to_string(ln.m_BranchCovered) +
                   ",\"branch_total\":" + std::to_string(ln.m_BranchTotal) + '}';
        }
        out += "],\"line_pct\":" + FormatPercent(f.m_LinePct) + ",\"branch_pct\":" + FormatPercent(f.m_BranchPct) + '}';
    }
    out += "],\"total_line_pct\":" + FormatPercent(summary.m_TotalLinePct) +
           ",\"total_branch_pct\":" + FormatPercent(summary.m_TotalBranchPct);
    return out;
}

auto FormatCoverageJson(const CoverageSummary& summary) -> std::string
{
    return "{\"schema_version\":\"1.0\"," + FormatCoverageJsonFields(summary) + "}\n";
}

auto FormatCoverageLcov(const CoverageSummary& summary) -> std::string
{
    std::string out;
    for (const auto& f : summary.m_Files)
    {
        out += "TN:\nSF:" + f.m_Path + "\n";
        for (const auto& ln : f.m_Lines)
        {
            out += "DA:" + std::to_string(ln.m_Line) + "," + std::to_string(ln.m_Hits) + "\n";
        }
        out += "LF:" + std::to_string(f.m_LinesTotal) + "\n";
        out += "LH:" + std::to_string(f.m_LinesCovered) + "\n";
        for (size_t bi = 0u; bi < f.m_Branches.size(); ++bi)
        {
            const auto& br = f.m_Branches[bi];
            out += "BRDA:" + std::to_string(br.m_Line) + ",0," + std::to_string(bi * 2u) + "," +
                   (br.m_TrueHits > 0u ? std::to_string(br.m_TrueHits) : std::string("-")) + "\n";
            out += "BRDA:" + std::to_string(br.m_Line) + ",0," + std::to_string(bi * 2u + 1u) + "," +
                   (br.m_FalseHits > 0u ? std::to_string(br.m_FalseHits) : std::string("-")) + "\n";
        }
        out += "BRF:" + std::to_string(f.m_BranchesTotal) + "\n";
        out += "BRH:" + std::to_string(f.m_BranchesCovered) + "\n";
        out += "end_of_record\n";
    }
    return out;
}

auto FormatCoverageSummary(const CoverageSummary& summary) -> std::string
{
    size_t maxPath = 5u;
    for (const auto& f : summary.m_Files)
    {
        maxPath = std::max(maxPath, f.m_Path.size());
    }
    std::ostringstream oss;
    oss << "Coverage summary:\n";
    for (const auto& f : summary.m_Files)
    {
        oss << "  " << std::left << std::setw(static_cast<int>(maxPath + 2u)) << f.m_Path << f.m_LinesCovered << "/"
            << f.m_LinesTotal << " lines (" << FormatPercent(f.m_LinePct) << "%)  " << f.m_BranchesCovered << "/"
            << f.m_BranchesTotal << " branches (" << FormatPercent(f.m_BranchPct) << "%)\n";
    }
    oss << "Total: " << summary.m_TotalLinesCovered << "/" << summary.m_TotalLines << " lines ("
        << FormatPercent(summary.m_TotalLinePct) << "%)  " << summary.m_TotalBranchesCovered << "/"
        << summary.m_TotalBranches << " branches (" << FormatPercent(summary.m_TotalBranchPct) << "%)\n";
    return oss.str();
}
} // namespace Agni::Cli
