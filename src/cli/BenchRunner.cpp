#include "cli/BenchRunner.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "cli/ProgramRun.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;

struct BenchEntry
{
    std::string m_Module, m_Name;
    size_t m_Index = 0;
};
struct BenchSampleRun
{
    std::vector<double> m_NsPerIter;
    uint64_t m_Iters = 0, m_TotalWallNs = 0, m_TotalCpuNs = 0, m_BytesPerIter = 0;
};
auto ListBenchEntries(const Fs::path& binary) -> std::expected<std::vector<BenchEntry>, Cp::Error>
{
    const auto k_Listing = Agni::TryCaptureProcess({binary.string(), "--agni-bench-list"}, k_ProgramOutputLimit);
    if (!k_Listing)
    {
        return std::unexpected(Cp::Error("PKG0010", "bench binary did not list its benches: " + k_Listing.error()));
    }
    if (k_Listing->m_ExitCode)
    {
        return std::unexpected(Cp::Error("PKG0010", "bench binary did not list its benches: " + k_Listing->m_Err));
    }
    std::vector<BenchEntry> entries;
    std::istringstream lines(k_Listing->m_Out);
    for (std::string line; std::getline(lines, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.empty())
        {
            continue;
        }
        const auto k_Tab = line.find('\t');
        if (k_Tab == std::string::npos)
        {
            return std::unexpected(Cp::Error("PKG0010", "bench binary listed a malformed line"));
        }
        entries.push_back({line.substr(0, k_Tab), line.substr(k_Tab + 1), entries.size()});
    }
    return entries;
}

auto RunBenchProcess(const Fs::path& binary, size_t index, size_t warmupMs, size_t samples)
    -> std::expected<BenchSampleRun, Cp::Error>
{
    auto res = Agni::TryCaptureProcess({binary.string(), "--agni-bench-run", std::to_string(index), "--warmup-ms",
                                        std::to_string(warmupMs), "--samples", std::to_string(samples)},
                                       k_ProgramOutputLimit, false, 0, nullptr, nullptr, nullptr, nullptr, false, true);
    if (!res)
    {
        return std::unexpected(Cp::Error("PKG0010", "bench #" + std::to_string(index) + " failed: " + res.error()));
    }
    if (res->m_ExitCode != 0)
    {
        return std::unexpected(Cp::Error("PKG0010", "bench #" + std::to_string(index) + " failed: " + res->m_Err));
    }
    BenchSampleRun out;
    std::istringstream lines(res->m_Out);
    for (std::string line; std::getline(lines, line);)
    {
        if (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        if (line.starts_with("agni-bench-sample "))
        {
            std::istringstream ls(line.substr(18));
            size_t idx = 0;
            uint64_t iters = 0;
            uint64_t wall = 0;
            if (ls >> idx >> iters >> wall && idx == index && iters > 0)
            {
                out.m_Iters = iters;
                out.m_TotalWallNs += wall;
                out.m_NsPerIter.push_back(static_cast<double>(wall) / static_cast<double>(iters));
            }
        }
        else if (line.starts_with("agni-bench-end "))
        {
            std::istringstream ls(line.substr(15));
            size_t idx = 0;
            uint64_t cpu = 0;
            uint64_t bpi = 0;
            if (ls >> idx >> cpu >> bpi && idx == index)
            {
                out.m_TotalCpuNs = cpu;
                out.m_BytesPerIter = bpi;
            }
        }
    }
    if (out.m_NsPerIter.empty())
    {
        return std::unexpected(Cp::Error("PKG0010", "bench #" + std::to_string(index) + " produced no samples"));
    }
    return out;
}

auto BenchMedian(std::vector<double> vals) -> double
{
    std::sort(vals.begin(), vals.end());
    const size_t k_N = vals.size();
    return (k_N % 2 == 1) ? vals[k_N / 2] : 0.5 * (vals[k_N / 2 - 1] + vals[k_N / 2]);
}

auto FormatBenchId(const BenchEntry& entry) -> std::string
{
    return entry.m_Module + "::" + entry.m_Name;
}

auto FormatBenchList(const std::vector<std::string>& ids) -> std::string
{
    std::string out;
    for (size_t i = 0; i < ids.size(); ++i)
    {
        if (i > 0)
        {
            out += ", ";
        }
        out += ids[i];
    }
    return out;
}

auto ResolveAbMatch(const BenchEntry& target, const std::vector<BenchEntry>& abEntries)
    -> std::expected<const BenchEntry*, Cp::Error>
{
    std::vector<const BenchEntry*> exactMatches;
    for (const auto& candidate : abEntries)
    {
        if (candidate.m_Module == target.m_Module && candidate.m_Name == target.m_Name)
        {
            exactMatches.push_back(&candidate);
        }
    }
    if (exactMatches.size() == 1)
    {
        return exactMatches[0];
    }
    if (exactMatches.size() > 1)
    {
        return std::unexpected(
            Cp::Error("PKG0010", "--ab binary has ambiguous exact match for bench '" + FormatBenchId(target) + "'"));
    }

    std::vector<const BenchEntry*> shortMatches;
    for (const auto& candidate : abEntries)
    {
        if (candidate.m_Name == target.m_Name)
        {
            shortMatches.push_back(&candidate);
        }
    }
    if (shortMatches.size() == 1)
    {
        return shortMatches[0];
    }
    if (shortMatches.size() > 1)
    {
        std::vector<std::string> candidateIds;
        candidateIds.reserve(shortMatches.size());
        for (const BenchEntry* candidate : shortMatches)
        {
            candidateIds.push_back(FormatBenchId(*candidate));
        }
        std::sort(candidateIds.begin(), candidateIds.end());
        return std::unexpected(Cp::Error("PKG0010", "--ab binary has ambiguous short-name match for bench '" +
                                                        FormatBenchId(target) + "'; candidates: [" +
                                                        FormatBenchList(candidateIds) + "]"));
    }
    return nullptr;
}
} // namespace

auto RunBenchmarks(ProjectReport& report, const ProjectBuild& build, const Project::FeatureSets& features,
                   const std::string& filter) -> std::expected<int, Cp::Error>
{
    const auto& options = build.m_Options.m_Bench;
    std::error_code ec;
    Fs::path savePath;
    if (!options.m_Save.empty())
    {
        savePath = Fs::absolute(options.m_Save, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot resolve --save path"));
        }
    }
    Fs::path abPath;
    if (!options.m_Ab.empty())
    {
        abPath = Fs::absolute(options.m_Ab, ec);
        if (ec)
        {
            return std::unexpected(Cp::Error("PKG0002", "cannot resolve --ab path"));
        }
    }
    const auto& maxRatio = options.m_MaxRatio;
    const auto& entry = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
    const auto k_Binary = build.m_EffectiveBuildRoot / (build.m_Options.m_Build.m_Release ? "release" : "dev") /
                          "bench" / (entry.m_Name + "-bench" + k_ExecutableSuffix);
    const auto k_BuiltRes = build.CompilePrimary(report, features, k_Binary, CompileKind::Benchmarks);
    if (!k_BuiltRes)
    {
        return std::unexpected(k_BuiltRes.error());
    }
    const int k_Built = *k_BuiltRes;
    if (k_Built)
    {
        report.Emit(k_Built);
        return k_Built;
    }
    if (!report.m_Json && report.m_Compiler)
    {
        Relay(std::cout, report.m_Compiler->m_Out);
        Relay(std::cerr, report.m_Compiler->m_Err);
    }
    report.m_Compiler.reset();
    const auto k_All = ListBenchEntries(k_Binary);
    if (!k_All)
    {
        return std::unexpected(k_All.error());
    }
    std::vector<BenchEntry> pending;
    for (const auto& e : *k_All)
    {
        if (filter.empty() || (e.m_Module + "::" + e.m_Name).find(filter) != std::string::npos)
        {
            pending.push_back(e);
        }
    }
    std::vector<BenchEntry> abEntries;
    if (!abPath.empty())
    {
        if (!Fs::exists(abPath, ec))
        {
            return std::unexpected(Cp::Error("PKG0001", "--ab binary not found: " + abPath.string()));
        }
        auto listed = ListBenchEntries(abPath);
        if (!listed)
        {
            return std::unexpected(listed.error());
        }
        abEntries = std::move(*listed);
    }
    std::vector<const BenchEntry*> abMatches;
    if (!abPath.empty())
    {
        if (pending.empty())
        {
            std::vector<std::string> unmatchedPrimary;
            unmatchedPrimary.reserve(k_All->size());
            for (const auto& entryItem : *k_All)
            {
                unmatchedPrimary.push_back(FormatBenchId(entryItem));
            }
            std::sort(unmatchedPrimary.begin(), unmatchedPrimary.end());

            std::vector<std::string> unmatchedAb;
            unmatchedAb.reserve(abEntries.size());
            for (const auto& entryItem : abEntries)
            {
                unmatchedAb.push_back(FormatBenchId(entryItem));
            }
            std::sort(unmatchedAb.begin(), unmatchedAb.end());

            return std::unexpected(
                Cp::Error("PKG0010", "--ab comparison has no matched benchmarks; primary unmatched: [" +
                                         FormatBenchList(unmatchedPrimary) + "]; ab unmatched: [" +
                                         FormatBenchList(unmatchedAb) + "]"));
        }

        abMatches.reserve(pending.size());
        std::vector<bool> abMatched(abEntries.size(), false);
        std::vector<std::string> unmatchedPrimary;
        for (const auto& b : pending)
        {
            const auto k_MatchRes = ResolveAbMatch(b, abEntries);
            if (!k_MatchRes)
            {
                return std::unexpected(k_MatchRes.error());
            }
            const BenchEntry* match = *k_MatchRes;
            abMatches.push_back(match);
            if (!match)
            {
                unmatchedPrimary.push_back(FormatBenchId(b));
            }
            else
            {
                const size_t k_Pos = static_cast<size_t>(match - abEntries.data());
                abMatched[k_Pos] = true;
            }
        }
        if (!unmatchedPrimary.empty())
        {
            std::sort(unmatchedPrimary.begin(), unmatchedPrimary.end());
            std::vector<std::string> unmatchedAb;
            for (size_t i = 0; i < abEntries.size(); ++i)
            {
                if (!abMatched[i])
                {
                    unmatchedAb.push_back(FormatBenchId(abEntries[i]));
                }
            }
            std::sort(unmatchedAb.begin(), unmatchedAb.end());
            std::string message =
                "--ab binary has unmatched benchmarks; primary unmatched: [" + FormatBenchList(unmatchedPrimary) + "]";
            if (!unmatchedAb.empty())
            {
                message += "; ab unmatched: [" + FormatBenchList(unmatchedAb) + "]";
            }
            return std::unexpected(Cp::Error("PKG0010", message));
        }
    }
    report.m_BenchRan = true;
    bool ratioExceeded = false;
    std::vector<std::string> unavailableRatios;
    for (size_t benchIdx = 0; benchIdx < pending.size(); ++benchIdx)
    {
        const auto& b = pending[benchIdx];
        const auto k_RunRes = RunBenchProcess(k_Binary, b.m_Index, 300, 25);
        if (!k_RunRes)
        {
            return std::unexpected(k_RunRes.error());
        }
        const auto& run = *k_RunRes;
        std::vector<double> sorted = run.m_NsPerIter;
        std::sort(sorted.begin(), sorted.end());
        const size_t k_N = sorted.size();
        const double k_Med = (k_N % 2 == 1) ? sorted[k_N / 2] : 0.5 * (sorted[k_N / 2 - 1] + sorted[k_N / 2]);
        const size_t k_P95Idx = std::min(k_N - 1, (k_N * 95) / 100);
        const double k_P95 = sorted[k_P95Idx];
        const double k_MinV = sorted.front();
        std::vector<double> absDev;
        absDev.reserve(k_N);
        for (const double k_X : sorted)
        {
            absDev.push_back(k_X >= k_Med ? k_X - k_Med : k_Med - k_X);
        }
        const double k_Mad = BenchMedian(std::move(absDev));
        const double k_Cw = run.m_TotalWallNs > 0
                                ? static_cast<double>(run.m_TotalCpuNs) / static_cast<double>(run.m_TotalWallNs)
                                : 1.0;
        std::optional<double> mbps;
        if (run.m_BytesPerIter > 0 && k_Med > 0.0)
        {
            mbps = (static_cast<double>(run.m_BytesPerIter) * 1000.0) / k_Med;
        }
        BenchCaseResult row{b.m_Module, b.m_Name, k_N,  run.m_Iters,  k_Med,        k_P95,       k_MinV,
                            k_Mad,      k_Cw,     mbps, std::nullopt, std::nullopt, std::nullopt};
        if (k_Cw < 0.9 && !report.m_Json)
        {
            std::cerr << Agni::k_ToolName << ": warning: bench " << b.m_Module << "::" << b.m_Name
                      << " cpu/wall = " << k_Cw << " (< 0.9, possible machine contention)\n";
        }
        if (!abPath.empty())
        {
            const BenchEntry* other = abMatches[benchIdx];
            constexpr size_t k_Rounds = 10;
            std::vector<double> ratios;
            ratios.reserve(k_Rounds);
            for (size_t r = 0; r < k_Rounds; ++r)
            {
                std::expected<BenchSampleRun, Cp::Error> sa = std::unexpected(Cp::Error("PKG0010", ""));
                std::expected<BenchSampleRun, Cp::Error> sb = std::unexpected(Cp::Error("PKG0010", ""));
                if ((r & 1U) == 0)
                {
                    sa = RunBenchProcess(k_Binary, b.m_Index, 80, 5);
                    if (!sa)
                    {
                        return std::unexpected(sa.error());
                    }
                    sb = RunBenchProcess(abPath, other->m_Index, 80, 5);
                    if (!sb)
                    {
                        return std::unexpected(sb.error());
                    }
                }
                else
                {
                    sb = RunBenchProcess(abPath, other->m_Index, 80, 5);
                    if (!sb)
                    {
                        return std::unexpected(sb.error());
                    }
                    sa = RunBenchProcess(k_Binary, b.m_Index, 80, 5);
                    if (!sa)
                    {
                        return std::unexpected(sa.error());
                    }
                }
                const double k_Ma = BenchMedian(sa->m_NsPerIter);
                const double k_Mb = BenchMedian(sb->m_NsPerIter);
                if (std::isfinite(k_Ma) && std::isfinite(k_Mb) && k_Ma > 0.0 && k_Mb > 0.0)
                {
                    ratios.push_back(k_Ma / k_Mb);
                }
            }
            if (!ratios.empty())
            {
                std::sort(ratios.begin(), ratios.end());
                row.m_RatioMin = ratios.front();
                row.m_RatioMax = ratios.back();
                row.m_RatioMedian = BenchMedian(ratios);
                if (maxRatio && *row.m_RatioMedian > *maxRatio)
                {
                    ratioExceeded = true;
                }
            }
            else
            {
                unavailableRatios.push_back(FormatBenchId(b));
            }
        }
        if (!report.m_Json)
        {
            std::cout << "bench " << row.m_Module << "::" << row.m_Name << " ... " << row.m_MedianNs
                      << " ns/iter (p95=" << row.m_P95Ns << ", min=" << row.m_MinNs << ", mad=" << row.m_MadNs
                      << ", cpu/wall=" << row.m_CpuWallRatio << ")";
            if (row.m_MbPerSec)
            {
                std::cout << " [" << *row.m_MbPerSec << " MB/s]";
            }
            if (row.m_RatioMedian)
            {
                std::cout << " [A/B median=" << *row.m_RatioMedian << "x, range=" << *row.m_RatioMin << ".."
                          << *row.m_RatioMax << "x]";
            }
            else if (!abPath.empty())
            {
                std::cout << " [A/B unavailable: no valid comparison ratio]";
            }
            std::cout << '\n';
        }
        report.m_BenchCases.push_back(std::move(row));
    }
    if (!savePath.empty())
    {
        std::ostringstream saved;
        saved << "{\"bench_cases\":[";
        for (size_t i = 0; i < report.m_BenchCases.size(); ++i)
        {
            const auto& b = report.m_BenchCases[i];
            if (i)
            {
                saved << ',';
            }
            saved << "{\"module\":" << Agni::Support::JsonString(b.m_Module)
                  << ",\"name\":" << Agni::Support::JsonString(b.m_Name) << ",\"samples\":" << b.m_Samples
                  << ",\"iters_per_sample\":" << b.m_ItersPerSample << ",\"median_ns\":" << b.m_MedianNs
                  << ",\"p95_ns\":" << b.m_P95Ns << ",\"min_ns\":" << b.m_MinNs << ",\"mad_ns\":" << b.m_MadNs
                  << ",\"cpu_wall_ratio\":" << b.m_CpuWallRatio << '}';
        }
        saved << "]}\n";
        if (const auto k_Written = Agni::TryWriteWholeFile(savePath, saved.str()); !k_Written)
        {
            return std::unexpected(Cp::Error("PKG0002", k_Written.error()));
        }
    }
    if (!unavailableRatios.empty())
    {
        report.Emit(1, "PKG0010",
                    "benchmark A/B comparison unavailable: no valid ratio computed for [" +
                        FormatBenchList(unavailableRatios) + "]");
        return 1;
    }
    if (ratioExceeded)
    {
        report.Emit(1, "PKG0010", "benchmark A/B median ratio exceeded --max-ratio");
        return 1;
    }
    report.Emit(0);
    return 0;
}
} // namespace Agni::Cli
