#include "cli/UnitTestRunner.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "base/Hash.hpp"
#include "cli/ProgramRun.hpp"
#include "cli/ProjectBuild.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "cli/Relay.hpp"
#include "cli/Runner.hpp"
#include "cli/SymbolizeSupport.hpp"
#include "DiagnosticRender.hpp"
#include "NativeTools.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "Progress.hpp"
#include "support/count/ParseCount.hpp"

namespace Agni::Cli
{
namespace
{
namespace Cp = Agni::Project;
namespace Fs = std::filesystem;

// The `agni test` progress summary (stderr, progress on only): counts, wall
// time, and the slowest tests by begin-to-end time as the watch saw it.
void PrintTestSummary(size_t passed, size_t failed, size_t skips, std::chrono::steady_clock::duration wall,
                      const std::vector<size_t>& pending, const std::vector<std::string>& labels,
                      const std::vector<std::optional<std::chrono::steady_clock::time_point>>& began,
                      const std::vector<std::optional<std::chrono::steady_clock::time_point>>& ended)
{
    const auto k_Seconds = [](std::chrono::steady_clock::duration spent)
    {
        const auto k_Ms = std::chrono::duration_cast<std::chrono::milliseconds>(spent).count();
        return k_Ms < 1000 ? std::to_string(k_Ms) + " ms"
                           : std::to_string(k_Ms / 1000) + "." + std::to_string(k_Ms / 100 % 10) + "s";
    };
    std::vector<std::pair<std::chrono::steady_clock::duration, size_t>> times;
    for (const size_t k_Index : pending)
    {
        const auto& start = began[k_Index];
        const auto& end = ended[k_Index];
        if (start && end && *end >= *start)
        {
            times.emplace_back(*end - *start, k_Index);
        }
    }
    constexpr size_t k_Slowest = 3;
    const auto k_Shown = std::min(times.size(), k_Slowest);
    std::partial_sort(times.begin(), times.begin() + static_cast<std::ptrdiff_t>(k_Shown), times.end(),
                      [](const auto& a, const auto& b)
                      {
                          return a.first > b.first;
                      });
    std::string line = "progress: tests done: " + std::to_string(passed) + " passed, " + std::to_string(failed) +
                       " failed, " + std::to_string(skips) + " skipped in " + k_Seconds(wall);
    for (size_t i = 0; i < k_Shown; ++i)
    {
        line += (i ? ", " : "; slowest: ") + labels[times[i].second] + " " + k_Seconds(times[i].first);
    }
    Agni::Progress::PrintLine(line);
}
auto ParseListingLines(const std::string& raw, std::vector<UnitTestResult>& out, size_t& preFilteredOut) -> bool
{
    out.clear();
    preFilteredOut = 0;
    std::istringstream lines(raw);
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
        if (line.starts_with("#filtered\t"))
        {
            const auto k_Count = Agni::ParseCount(line.substr(10));
            if (!k_Count)
            {
                return false;
            }
            preFilteredOut += *k_Count;
            continue;
        }
        const auto k_First = line.find('\t');
        const auto k_Second = k_First == std::string::npos ? k_First : line.find('\t', k_First + 1);
        if (k_Second == std::string::npos)
        {
            return false;
        }
        const auto k_Third = line.find('\t', k_Second + 1);
        const auto k_Panics = line.substr(k_First + 1, k_Second - k_First - 1);
        const auto k_Name = k_Third == std::string::npos ? line.substr(k_Second + 1)
                                                         : line.substr(k_Second + 1, k_Third - k_Second - 1);
        bool serial = false;
        std::vector<std::string> tags;
        if (k_Third != std::string::npos)
        {
            const auto k_Meta = line.substr(k_Third + 1);
            for (size_t pos = 0; pos <= k_Meta.size();)
            {
                const auto k_Comma = std::min(k_Meta.find(',', pos), k_Meta.size());
                const auto k_Item = k_Meta.substr(pos, k_Comma - pos);
                if (k_Item == "@serial")
                {
                    serial = true;
                }
                else if (!k_Item.empty())
                {
                    tags.push_back(k_Item);
                }
                pos = k_Comma + 1;
            }
        }
        out.push_back({line.substr(0, k_First), k_Name, k_Panics == "-" ? std::string() : k_Panics, "", "", "", "",
                       serial, std::move(tags)});
    }
    return true;
}

auto TryLoadDiscoverySidecar(const Fs::path& sidecarPath, const std::string& expectedDigest,
                             std::vector<UnitTestResult>& out, size_t& preFilteredOut) -> bool
{
    const auto k_SidecarText = Agni::TryReadWholeFile(sidecarPath);
    if (!k_SidecarText)
    {
        return false;
    }
    constexpr std::string_view k_Header = "agni-test-list-v1\ndigest=";
    if (!k_SidecarText->starts_with(k_Header))
    {
        return false;
    }
    const size_t k_DigestEnd = k_SidecarText->find('\n', k_Header.size());
    if (k_DigestEnd == std::string::npos)
    {
        return false;
    }
    const std::string_view k_StoredDigest(k_SidecarText->data() + k_Header.size(), k_DigestEnd - k_Header.size());
    if (k_StoredDigest != expectedDigest)
    {
        return false;
    }
    constexpr std::string_view k_Sep = "---\n";
    if (k_DigestEnd + 1 + k_Sep.size() > k_SidecarText->size() ||
        std::string_view(k_SidecarText->data() + k_DigestEnd + 1, k_Sep.size()) != k_Sep)
    {
        return false;
    }
    const std::string k_Payload = k_SidecarText->substr(k_DigestEnd + 1 + k_Sep.size());
    if (!k_Payload.empty() && k_Payload.back() != '\n')
    {
        return false;
    }
    return ParseListingLines(k_Payload, out, preFilteredOut);
}
} // namespace

// L3 (D639): builds the unit test binary of the entry package, lists its tests,
// filters by command-line options, and runs parallelizable tests across worker
// threads (default: host core count) followed by `@test::serial` tests on one
// worker; a panic ends that child process, which continues with the remaining
// indices of its batch. Nonzero = build failure (emitted; `report.unit_ran`
// false) or failed test (emitted only with `opts.fail_fast`).
auto RunUnitTests(ProjectReport& report, const ProjectBuild& build, const Project::FeatureSets& features,
                  const std::string& filter, std::size_t testWorkers, const UnitTestSelectionContext* selection)
    -> std::expected<int, Cp::Error>
{
    if (selection != nullptr && selection->m_DiscoveryComplete != nullptr)
    {
        *selection->m_DiscoveryComplete = false;
    }
    if (selection != nullptr && selection->m_BatchFailures != nullptr)
    {
        selection->m_BatchFailures->clear();
    }
    const auto& opts = build.m_Options.m_Test;
    if (!report.m_Graph)
    {
        return std::unexpected(Cp::Error("PKG0010", "missing package graph"));
    }
    const auto& entry = report.m_Graph->m_Packages.at(report.m_Graph->m_Entry);
    const bool k_FilteredUnitBuild = !filter.empty() && !opts.m_List && !opts.m_Affected && !opts.m_Failed &&
                                     (selection == nullptr || selection->m_AllowedUnitIds == nullptr);
    const std::string_view k_TargetExeSuffix = std::string_view(build.m_Selected.m_Os) == "windows" ? ".exe" : "";
    const std::string k_BinName =
        k_FilteredUnitBuild
            ? (entry.m_Name + "-tests-" + Agni::HashHex(filter).substr(0, 8) + std::string(k_TargetExeSuffix))
            : (entry.m_Name + "-tests" + std::string(k_TargetExeSuffix));
    const bool k_IsForeignTarget = std::string_view(build.m_Selected.m_Name) !=
                                   Agni::ResolveDefaultTarget(Agni::NativeTools::BundledDefaultProfile()).m_Name;
    const Fs::path k_TargetBuildRoot =
        k_IsForeignTarget ? (build.m_EffectiveBuildRoot / build.m_Selected.m_Name) : build.m_EffectiveBuildRoot;
    const auto k_Binary =
        k_TargetBuildRoot / (build.m_Options.m_Build.m_Release ? "release" : "dev") / "tests" / k_BinName;
    const auto k_BuiltRes =
        build.CompilePrimary(report, features, k_Binary, CompileKind::UnitTests, k_FilteredUnitBuild ? filter : "");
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
    if (report.m_Compiler)
    {
        if (!report.m_Json)
        {
            Relay(std::cout, report.m_Compiler->m_Out);
            Relay(std::cerr, report.m_Compiler->m_Err);
        }
        else if (build.m_Options.m_Build.m_ExplainCache && !report.m_Compiler->m_Err.empty())
        {
            Relay(std::cerr, report.m_Compiler->m_Err);
        }
    }
    report.m_Compiler.reset();
    if (selection != nullptr && selection->m_BuiltBinary != nullptr)
    {
        *selection->m_BuiltBinary = k_Binary;
    }
    if (selection != nullptr && selection->m_NoRun)
    {
        return 0;
    }
    report.m_UnitRan = true;

    const auto k_DiscoveryStart = std::chrono::steady_clock::now();
    std::vector<UnitTestResult> all;
    size_t preFilteredOut = 0;
    const Fs::path k_SidecarPath(k_Binary.string() + ".agni-test-list.v1");
    const bool k_AllowDiscoveryCache = !opts.m_NoCache && !opts.m_Coverage && !build.m_Options.m_Build.m_NoIncremental;
    std::string binaryDigest;
    bool discoveryCacheHit = false;
    if (k_AllowDiscoveryCache)
    {
        if (const auto k_BinBytes = Agni::TryReadWholeFile(k_Binary))
        {
            binaryDigest = Agni::HashHex(*k_BinBytes);
            discoveryCacheHit = TryLoadDiscoverySidecar(k_SidecarPath, binaryDigest, all, preFilteredOut);
        }
    }
    if (!discoveryCacheHit)
    {
        const auto k_ListArgv = (selection != nullptr && selection->m_ExecutionPlan != nullptr)
                                    ? BuildRunnerArgv(*selection->m_ExecutionPlan, k_Binary, {"--agni-test-list"})
                                    : std::vector<std::string>{k_Binary.string(), "--agni-test-list"};
#ifdef _WIN32
        const std::vector<std::pair<std::string, std::string>> k_ListEnv = {{"LLVM_PROFILE_FILE", "NUL"}};
#else
        const std::vector<std::pair<std::string, std::string>> k_ListEnv = {{"LLVM_PROFILE_FILE", "/dev/null"}};
#endif
        const auto k_Listing =
            Agni::TryCaptureProcess(k_ListArgv, k_ProgramOutputLimit, false, 0, nullptr, nullptr, &k_ListEnv);
        if (!k_Listing)
        {
            return std::unexpected(Cp::Error("PKG0010", "test binary did not list its tests: " + k_Listing.error()));
        }
        if (k_Listing->m_ExitCode)
        {
            return std::unexpected(Cp::Error("PKG0010", "test binary did not list its tests: " + k_Listing->m_Err));
        }
        if (k_Listing->m_Truncated || (!k_Listing->m_Out.empty() && k_Listing->m_Out.back() != '\n'))
        {
            return std::unexpected(Cp::Error("PKG0010", "test binary listing output was truncated"));
        }
        if (!ParseListingLines(k_Listing->m_Out, all, preFilteredOut))
        {
            return std::unexpected(Cp::Error("PKG0010", "test binary listed a malformed line"));
        }
        if (k_AllowDiscoveryCache)
        {
            if (binaryDigest.empty())
            {
                if (const auto k_BinBytes = Agni::TryReadWholeFile(k_Binary))
                {
                    binaryDigest = Agni::HashHex(*k_BinBytes);
                }
            }
            if (!binaryDigest.empty())
            {
                const std::string k_SidecarContent =
                    "agni-test-list-v1\ndigest=" + binaryDigest + "\n---\n" + k_Listing->m_Out;
                if (const auto k_Wr = Agni::TryReplaceFileContents(k_SidecarPath, k_SidecarContent); !k_Wr)
                {
                    // Discovery cache is best-effort; fallback relisting remains authoritative.
                }
            }
        }
    }
    report.m_Phases.push_back({"test_discovery", ElapsedMilliseconds(k_DiscoveryStart), discoveryCacheHit});
    report.m_UnitFiltered += preFilteredOut;

    const bool k_DiscoveryComplete = !k_FilteredUnitBuild && preFilteredOut == 0;
    if (selection != nullptr && selection->m_DiscoveryComplete != nullptr)
    {
        *selection->m_DiscoveryComplete = k_DiscoveryComplete;
    }
    if (selection != nullptr && selection->m_AllDiscoveredIds != nullptr)
    {
        selection->m_AllDiscoveredIds->clear();
        if (k_DiscoveryComplete)
        {
            selection->m_AllDiscoveredIds->reserve(all.size());
            for (const auto& t : all)
            {
                selection->m_AllDiscoveredIds->push_back("unit::" + t.m_Module + "::" + t.m_Name);
            }
        }
    }

    const auto k_MatchesFilter = [&](const UnitTestResult& test) -> bool
    {
        const std::string k_Full = test.m_Module + "::" + test.m_Name;
        if (k_Full.find(filter) == std::string::npos)
        {
            return false;
        }
        for (const auto& excluded : opts.m_Excludes)
        {
            if (k_Full.find(excluded) != std::string::npos)
            {
                return false;
            }
        }
        const auto k_HasTag = [&](const std::string& wanted)
        {
            return std::find(test.m_Tags.begin(), test.m_Tags.end(), wanted) != test.m_Tags.end();
        };
        if (!opts.m_IncludeTags.empty() && std::none_of(opts.m_IncludeTags.begin(), opts.m_IncludeTags.end(), k_HasTag))
        {
            return false;
        }
        if (std::any_of(opts.m_ExcludeTags.begin(), opts.m_ExcludeTags.end(), k_HasTag))
        {
            return false;
        }
        if (selection != nullptr && selection->m_AllowedUnitIds != nullptr)
        {
            const std::string k_Id = "unit::" + k_Full;
            if (!selection->m_AllowedUnitIds->contains(k_Id))
            {
                return false;
            }
        }
        return true;
    };
    std::vector<size_t> pending;
    std::vector<size_t> parallelPending;
    std::vector<size_t> serialPending;
    size_t matchedOrdinal = 0;
    for (size_t i = 0; i < all.size(); ++i)
    {
        if (k_MatchesFilter(all[i]))
        {
            const bool k_InShard =
                opts.m_ShardCount == 0 || (matchedOrdinal % opts.m_ShardCount) == (opts.m_ShardIndex - 1);
            ++matchedOrdinal;
            if (k_InShard)
            {
                pending.push_back(i);
                (all[i].m_Serial ? serialPending : parallelPending).push_back(i);
            }
            else
            {
                ++report.m_UnitFiltered;
            }
        }
        else
        {
            ++report.m_UnitFiltered;
        }
    }
    if (opts.m_List)
    {
        if (selection != nullptr && selection->m_ListedUnits != nullptr)
        {
            selection->m_ListedUnits->clear();
            selection->m_ListedUnits->reserve(pending.size());
            for (const size_t k_Idx : pending)
            {
                selection->m_ListedUnits->push_back(all[k_Idx]);
            }
        }
        return 0;
    }
    const auto k_Start = std::chrono::steady_clock::now();
    std::vector<bool> done(all.size());
    std::vector<size_t> printOrder;
    printOrder.reserve(parallelPending.size() + serialPending.size());
    printOrder.insert(printOrder.end(), parallelPending.begin(), parallelPending.end());
    printOrder.insert(printOrder.end(), serialPending.begin(), serialPending.end());
    std::vector<std::string> rendered(all.size());
    size_t nextToPrint = 0;
    using Clock = std::chrono::steady_clock;
    const bool k_Live = Agni::Progress::Enabled();
    const bool k_TrackTiming =
        k_Live || (report.m_Json && selection != nullptr && selection->m_UnitDurationsMs != nullptr);
    std::vector<std::string> labels;
    std::vector<std::optional<Clock::time_point>> began;
    std::vector<std::optional<Clock::time_point>> ended;
    if (k_TrackTiming)
    {
        if (k_Live)
        {
            labels.reserve(all.size());
            for (const auto& test : all)
            {
                labels.push_back(test.m_Module + "::" + test.m_Name);
            }
        }
        began.resize(all.size());
        ended.resize(all.size());
    }
    std::optional<Agni::Progress::Scope> stage;
    if (k_Live)
    {
        stage.emplace(Agni::Progress::Stage::Tests, pending.size());
    }
    std::mutex ioMu;
    const auto k_PrintResult = [&](const std::string& text)
    {
        const Agni::Progress::Hold k_Hold;
        std::cout << text;
        std::cout.flush();
    };
    const auto k_FlushOrdered = [&]
    {
        while (nextToPrint < printOrder.size() && done[printOrder[nextToPrint]])
        {
            const size_t k_Idx = printOrder[nextToPrint++];
            if (!rendered[k_Idx].empty())
            {
                k_PrintResult(rendered[k_Idx]);
                rendered[k_Idx].clear();
            }
        }
    };
    const auto k_Finish = [&](size_t index, bool returned, const std::string& panic, bool endedInWatch)
    {
        auto& test = all[index];
        const bool k_Expected = test.m_ExpectedPanic.empty() ? returned : panic == test.m_ExpectedPanic;
        test.m_Status = k_Expected ? "pass" : "fail";
        if (!k_Expected)
        {
            test.m_Message = test.m_ExpectedPanic.empty()
                                 ? (panic.empty() ? "the test process ended" : "panicked " + panic)
                             : returned ? "expected panic " + test.m_ExpectedPanic + ", test returned"
                                        : "expected panic " + test.m_ExpectedPanic + ", got " +
                                              (panic.empty() ? "an abnormal exit" : panic);
        }
        const std::lock_guard<std::mutex> k_Lock(ioMu);
        done[index] = true;
        if (k_Live)
        {
            if (!k_Expected)
            {
                Agni::Progress::Add(Agni::Progress::g_State.m_Failed);
            }
            if (!endedInWatch)
            {
                Agni::Progress::Advance();
            }
        }
        if (!report.m_Json && !(report.m_Quiet && k_Expected))
        {
            const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
            const std::string k_StatusLabel = k_Expected
                                                  ? (std::string(k_P.m_GreenBold) + "ok" + std::string(k_P.m_Reset))
                                                  : (std::string(k_P.m_RedBold) + "FAILED" + std::string(k_P.m_Reset));
            std::string detail;
            if (!k_Expected)
            {
                detail = "  " + test.m_Message + '\n' + test.m_Err;
                if (!test.m_Out.empty())
                {
                    if (!test.m_Err.empty() && test.m_Err.back() != '\n')
                    {
                        detail += '\n';
                    }
                    detail += test.m_Out;
                }
            }
            rendered[index] = "test " + test.m_Module + "::" + test.m_Name + " ... " + k_StatusLabel + '\n' + detail;
        }
        k_FlushOrdered();
    };
    // L-3 (D1049): `std::test::skip(reason)` printed `agni-test-skip <reason>`
    // and exited 77.
    const auto k_Skipped = [&](size_t index, const std::string& reason)
    {
        auto& test = all[index];
        test.m_Status = "skipped";
        test.m_Message = reason;
        const std::lock_guard<std::mutex> k_Lock(ioMu);
        done[index] = true;
        if (k_Live)
        {
            Agni::Progress::Add(Agni::Progress::g_State.m_Skipped);
            Agni::Progress::Advance();
        }
        if (!report.m_Json && !report.m_Quiet)
        {
            const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
            rendered[index] = "test " + test.m_Module + "::" + test.m_Name + " ... " + std::string(k_P.m_YellowBold) +
                              "skipped" + std::string(k_P.m_Reset) + (reason.empty() ? std::string() : ": " + reason) +
                              '\n';
        }
        k_FlushOrdered();
    };
    constexpr int k_SkipStatus = 77;
    std::mutex batchMu;
    std::vector<std::string> batchFailures;
    const auto k_SymbolizeErr = [&](std::string err) -> std::string
    {
        if (err.find("agni-frame ") != std::string::npos)
        {
            std::string warning;
            err = SymbolizeLog(k_Binary, err, warning);
        }
        return err;
    };
    // P2 a1: one run's argv stays under the Windows command-line limit (32767
    // UTF-16 units, quotes included), so a package with thousands of tests runs
    // them in batches.
    constexpr size_t k_TestRunCommandLimit = 16384;
    const auto k_RunSlice = [&](const std::vector<size_t>& items, size_t sliceBegin, size_t sliceEnd)
    {
        size_t pos = sliceBegin;
        std::string partialLine;
        const std::function<void(std::string_view)> k_Watch = [&](std::string_view chunk)
        {
            for (const char k_C : chunk)
            {
                if (k_C != '\n')
                {
                    if (partialLine.size() < 64)
                    { // markers are short; longer lines are output
                        partialLine += k_C;
                    }
                    continue;
                }
                std::string_view line(partialLine);
                if (line.ends_with('\r'))
                {
                    line.remove_suffix(1);
                }
                const bool k_Begin = line.starts_with("agni-test-begin ");
                if (k_Begin || line.starts_with("agni-test-end "))
                {
                    const auto k_Digits = line.substr(k_Begin ? 16 : 14);
                    const auto k_Index = Agni::ParseCount(k_Digits);
                    if (k_Index && *k_Index < all.size())
                    {
                        (k_Begin ? began : ended)[*k_Index] = Clock::now();
                        if (k_Live)
                        {
                            const std::lock_guard<std::mutex> k_Lock(ioMu);
                            if (k_Begin)
                            {
                                Agni::Progress::WorkingOn(&labels[*k_Index]);
                            }
                            else
                            {
                                Agni::Progress::Advance();
                            }
                        }
                    }
                }
                partialLine.clear();
            }
        };
        while (pos < sliceEnd)
        {
            partialLine.clear();
            std::vector<std::string> run{k_Binary.string(), "--agni-test-run"};
            size_t length = k_Binary.string().size() + 20;
            size_t batchEnd = pos;
            for (; batchEnd < sliceEnd; ++batchEnd)
            {
                auto index = std::to_string(items[batchEnd]);
                if (batchEnd > pos && length + index.size() + 3 > k_TestRunCommandLimit)
                {
                    break;
                }
                length += index.size() + 3; // quotes + separator
                run.push_back(std::move(index));
            }
            const std::vector<std::string> k_ExecArgv =
                (selection != nullptr && selection->m_ExecutionPlan != nullptr)
                    ? BuildRunnerArgv(*selection->m_ExecutionPlan, k_Binary,
                                      std::vector<std::string>(run.begin() + 1, run.end()))
                    : run;
            std::vector<std::pair<std::string, std::string>> childEnv;
            if (selection != nullptr && selection->m_ProfileFilePattern.has_value())
            {
                childEnv.emplace_back("LLVM_PROFILE_FILE", *selection->m_ProfileFilePattern);
            }
            const auto k_BatchStart = Clock::now();
            auto result = Agni::TryCaptureProcess(k_ExecArgv, k_ProgramOutputLimit, false, 0, nullptr, nullptr,
                                                  childEnv.empty() ? nullptr : &childEnv,
                                                  k_TrackTiming ? &k_Watch : nullptr, false, true);
            if (!result)
            {
                for (; pos < sliceEnd; ++pos)
                {
                    all[items[pos]].m_Err = result.error();
                    k_Finish(items[pos], false, "", false);
                }
                break;
            }
            const auto k_RunEnded = Clock::now();
            std::optional<size_t> current;
            std::optional<std::string> skipReason; // of `current`
            std::string output;
            bool batchProtocolError = false;
            std::string batchProtocolMsg;
            std::istringstream stream(result->m_Out);
            for (std::string line; std::getline(stream, line);)
            {
                if (!line.empty() && line.back() == '\r')
                {
                    line.pop_back();
                }
                if (line.starts_with("agni-test-begin ") || line.starts_with("agni-test-end "))
                {
                    const bool k_Begin = line.starts_with("agni-test-begin ");
                    const auto k_ParsedIndex = Agni::ParseCount(line.substr(k_Begin ? 16 : 14));
                    if (!k_ParsedIndex)
                    {
                        batchProtocolError = true;
                        batchProtocolMsg = "malformed test runner marker: " + line;
                        break;
                    }
                    const auto k_Index = static_cast<size_t>(*k_ParsedIndex);
                    if (k_Begin)
                    {
                        if (current.has_value() || pos >= batchEnd || k_Index >= all.size() || k_Index != items[pos])
                        {
                            batchProtocolError = true;
                            batchProtocolMsg = "unexpected test begin marker: " + line;
                            break;
                        }
                        current = k_Index;
                        skipReason.reset();
                        output.clear();
                    }
                    else
                    {
                        if (!current.has_value() || pos >= batchEnd || *current != k_Index || k_Index != items[pos] ||
                            k_Index >= all.size())
                        {
                            batchProtocolError = true;
                            batchProtocolMsg = "unexpected test end marker: " + line;
                            break;
                        }
                        while (!output.empty() && output.back() == '\n')
                        {
                            output.pop_back();
                        }
                        all[k_Index].m_Out = output.empty() ? output : output + '\n';
                        k_Finish(k_Index, true, "", true);
                        current.reset();
                        ++pos;
                    }
                    continue;
                }
                if (current && line.starts_with("agni-test-skip "))
                {
                    skipReason = line.substr(15);
                    continue;
                }
                if (current)
                {
                    output += line + '\n';
                }
            }
            if (batchProtocolError)
            {
                const std::string k_Err = k_SymbolizeErr(result->m_Err);
                std::string detail = batchProtocolMsg;
                if (!k_Err.empty())
                {
                    detail += '\n';
                    detail += k_Err;
                }
                const std::string& detailRef = detail;
                bool failedAny = false;
                if (current.has_value() && *current < all.size())
                {
                    while (!output.empty() && output.back() == '\n')
                    {
                        output.pop_back();
                    }
                    all[*current].m_Out = output.empty() ? output : output + '\n';
                    all[*current].m_Err = detailRef;
                    k_Finish(*current, false, "", false);
                    failedAny = true;
                    if (pos < batchEnd && *current == items[pos])
                    {
                        ++pos;
                    }
                    current.reset();
                }
                for (; pos < sliceEnd; ++pos)
                {
                    all[items[pos]].m_Err = detailRef;
                    k_Finish(items[pos], false, "", false);
                    failedAny = true;
                }
                if (!failedAny)
                {
                    const std::lock_guard<std::mutex> k_Lock(batchMu);
                    batchFailures.push_back(detailRef);
                }
                break;
            }
            if (k_TrackTiming && current && !ended[*current])
            {
                ended[*current] = k_RunEnded; // a skip or a panic ends the run inside the test
            }
            if (k_TrackTiming && current && !began[*current])
            {
                began[*current] = k_BatchStart;
            }
            if (current && skipReason && result->m_ExitCode == k_SkipStatus)
            {
                while (!output.empty() && output.back() == '\n')
                {
                    output.pop_back();
                }
                all[*current].m_Out = output.empty() ? output : output + '\n';
                k_Skipped(*current, *skipReason);
                ++pos;
                continue;
            }
            if (!current)
            {
                if (pos == batchEnd)
                {
                    if (result->m_ExitCode != 0)
                    {
                        const std::string k_Err = k_SymbolizeErr(result->m_Err);
                        std::string msg = "test batch exited with code " + std::to_string(result->m_ExitCode) +
                                          " after all tests completed";
                        if (!k_Err.empty())
                        {
                            msg += '\n';
                            msg += k_Err;
                        }
                        {
                            const std::lock_guard<std::mutex> k_Lock(batchMu);
                            batchFailures.push_back(std::move(msg));
                        }
                        if (opts.m_FailFast || pos >= sliceEnd)
                        {
                            break;
                        }
                        continue;
                    }
                    if (pos < sliceEnd)
                    {
                        continue; // this batch ran to the end: start the next one
                    }
                    break;
                }
                if (pos < sliceEnd)
                {
                    // Ended between tests (not a panic inside one): every remaining test
                    // fails.
                    const std::string k_Err = k_SymbolizeErr(result->m_Err);
                    for (; pos < sliceEnd; ++pos)
                    {
                        all[items[pos]].m_Err = k_Err;
                        k_Finish(items[pos], false, "", false);
                    }
                }
                break;
            }
            // The process died inside `*current`: the panic line is `file:line:col:
            // Pxxxx: ...`.
            const std::string k_Err = k_SymbolizeErr(result->m_Err);
            const auto& err = k_Err;
            std::string panic;
            for (size_t at = err.find(": P"); at != std::string::npos; at = err.find(": P", at + 1))
            {
                const auto k_Code = err.substr(at + 2, 6);
                if (k_Code.size() == 6 && k_Code[5] == ':' &&
                    std::all_of(k_Code.begin() + 1, k_Code.begin() + 5,
                                [](char c)
                                {
                                    return c >= '0' && c <= '9';
                                }))
                {
                    panic = k_Code.substr(0, 5);
                    break;
                }
            }
            while (!output.empty() && output.back() == '\n')
            {
                output.pop_back();
            }
            all[*current].m_Out = output.empty() ? output : output + '\n';
            all[*current].m_Err = err;
            k_Finish(*current, false, panic, false);
            ++pos;
        }
    };
    const size_t k_Workers = testWorkers > 0 ? std::min(testWorkers, std::max<size_t>(1, parallelPending.size()))
                                             : Agni::DefaultWorkers(parallelPending.size());
    if (!parallelPending.empty())
    {
        if (k_Workers <= 1)
        {
            k_RunSlice(parallelPending, 0, parallelPending.size());
        }
        else
        {
            const size_t k_Chunk = std::clamp<size_t>(parallelPending.size() / (k_Workers * 4), 1, 32);
            const size_t k_ChunkCount = (parallelPending.size() + k_Chunk - 1) / k_Chunk;
            Agni::RunPool(k_Workers, k_ChunkCount,
                          [&](size_t chunkIdx)
                          {
                              const size_t k_Begin = chunkIdx * k_Chunk;
                              const size_t k_End = std::min(k_Begin + k_Chunk, parallelPending.size());
                              k_RunSlice(parallelPending, k_Begin, k_End);
                              return true;
                          });
        }
    }
    if (!serialPending.empty())
    {
        k_RunSlice(serialPending, 0, serialPending.size());
    }
    report.m_UnitTests.reserve(pending.size());
    if (selection != nullptr && selection->m_UnitDurationsMs != nullptr)
    {
        selection->m_UnitDurationsMs->clear();
        selection->m_UnitDurationsMs->reserve(pending.size());
    }
    for (const size_t k_Index : pending)
    {
        if (selection != nullptr && selection->m_UnitDurationsMs != nullptr)
        {
            uint64_t ms = 0u;
            if (k_TrackTiming)
            {
                const auto& beginTime = began[k_Index];
                const auto& endTime = ended[k_Index];
                if (beginTime && endTime && *endTime >= *beginTime)
                {
                    ms = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(*endTime - *beginTime).count());
                }
            }
            selection->m_UnitDurationsMs->push_back(ms);
        }
        report.m_UnitTests.push_back(std::move(all[k_Index]));
    }
    report.m_Phases.push_back({"unit_tests", ElapsedMilliseconds(k_Start), std::nullopt});
    size_t failed = 0;
    size_t skips = 0;
    for (const auto& test : report.m_UnitTests)
    {
        failed += test.m_Status == "fail" ? 1 : 0;
        skips += test.m_Status == "skipped" ? 1 : 0;
    }
    if (k_Live)
    {
        Agni::Progress::ResetCounts(pending.size(), report.m_UnitTests.size());
        stage.reset(); // the plain `progress: tests` line, before the summary
        PrintTestSummary(report.m_UnitTests.size() - failed - skips, failed, skips, Clock::now() - k_Start, pending,
                         labels, began, ended);
    }
    if (selection != nullptr && selection->m_BatchFailures != nullptr)
    {
        *selection->m_BatchFailures = batchFailures;
    }
    const bool k_AnyFailure = failed > 0 || !batchFailures.empty();
    if (!report.m_Json)
    {
        for (const auto& bf : batchFailures)
        {
            std::cerr << bf;
            if (bf.empty() || bf.back() != '\n')
            {
                std::cerr << '\n';
            }
        }
        const auto k_P = Agni::MakeAnsiPalette(report.m_Color);
        const std::string k_SummaryStatus = k_AnyFailure
                                                ? (std::string(k_P.m_RedBold) + "FAILED" + std::string(k_P.m_Reset))
                                                : (std::string(k_P.m_GreenBold) + "ok" + std::string(k_P.m_Reset));
        std::cout << "test result: " << k_SummaryStatus << ". " << report.m_UnitTests.size() - failed - skips
                  << " passed; " << failed << " failed; " << skips << " skipped; " << report.m_UnitFiltered
                  << " filtered out\n";
    }
    if (k_AnyFailure)
    {
        if (opts.m_FailFast && !(report.m_Json && selection != nullptr && selection->m_UnitDurationsMs != nullptr))
        {
            std::string message;
            if (failed)
            {
                message = std::to_string(failed) + " test(s) failed";
            }
            for (const auto& bf : batchFailures)
            {
                if (!message.empty())
                {
                    message += "; ";
                }
                message += bf;
            }
            report.Emit(1, "PKG0010", message);
        }
        return 1;
    }
    return 0;
}
} // namespace Agni::Cli
