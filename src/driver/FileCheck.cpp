#include "driver/FileCheck.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#include "analysis/PassReport.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "base/LengthPrefix.hpp"
#include "borrow/Check.hpp"
#include "borrow/Facts.hpp"
#include "cache/InstanceVerdict.hpp"
#include "cache/RecordFields.hpp"
#include "cache/StdlibCache.hpp"
#include "cache/Summary.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/ModuleLoad.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/PinningReport.hpp"
#include "driver/SnapshotPlan.hpp"
#include "ffi/CHeader.hpp"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "support/json_escape/JsonEscape.hpp"
#include "sema/body/RunStats.hpp"
#include "sema/CheckProgram.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "transform/AsyncTransform.hpp"
namespace Agni
{
namespace
{
namespace Fs = std::filesystem;
// Test-only (R3d.5): one JSON line per borrow fact, `{"kind":"move"|"loan",
// ...}`, byte spans.
void WriteBorrowFacts(const std::string& path, const BorrowFacts& facts, Source& source)
{
    const auto k_Span = [](Span s)
    {
        return "[" + std::to_string(s.m_Start) + "," + std::to_string(s.m_End) + "]";
    };
    std::string text;
    for (const auto& move : facts.m_Moves)
    {
        text += "{\"kind\":\"move\",\"file\":" + Agni::Support::JsonString(move.m_Source->m_Path) +
                ",\"site\":" + k_Span(move.m_Site) + ",\"value\":" + k_Span(move.m_Value) +
                ",\"certain\":" + (move.m_Certain ? "true" : "false") + "}\n";
    }
    for (const auto& loan : facts.m_Loans)
    {
        text += "{\"kind\":\"loan\",\"file\":" + Agni::Support::JsonString(loan.m_Source->m_Path) +
                ",\"taken\":" + k_Span(loan.m_Taken) + ",\"mut\":" + (loan.m_Mut ? "true" : "false") +
                ",\"live\":" + std::to_string(loan.m_Live.size()) + "}\n";
    }
    if (auto wr = TryWriteWholeFile(path, text); !wr)
    {
        RecordFailure(source, Diagnostic{"E9000", wr.error(), {0, 0}, source.Locate({0, 0})});
    }
}

constexpr std::string_view k_InstanceVerdictPredsHeader = "agni-instance-verdict-preds 1\n";
constexpr std::string_view k_InstanceVerdictPredsMacDomain = "agni-instance-verdict-preds-mac-1\n";
constexpr size_t k_InstanceVerdictPredsKeyLimit = size_t{1} << 16U;
constexpr size_t k_InstanceVerdictPredsUnitLimit = size_t{1} << 20U;

auto ReadUnitPredictions(const Digest& secret, const Fs::path& dir, const std::string& filename, const Digest& slotKey)
    -> std::optional<std::unordered_map<std::string, Digest>>
{
    if (!TryRequireNoLinks(dir, filename, "instance verdict predictions file"))
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(dir / filename, k_InstanceVerdictMaxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    std::string_view bytes = k_Read.m_Text;
    if (bytes.size() > k_InstanceVerdictMaxBytes || !bytes.starts_with(k_InstanceVerdictPredsHeader))
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_InstanceVerdictPredsHeader.size());
    constexpr std::string_view k_MacTag = "mac ";
    if (bytes.size() < k_MacTag.size() + 64 + 1 || !bytes.starts_with(k_MacTag) || bytes[k_MacTag.size() + 64] != '\n')
    {
        return std::nullopt;
    }
    const auto k_Recorded = CacheInternal::ParseHex(bytes.substr(k_MacTag.size(), 64));
    if (!k_Recorded)
    {
        return std::nullopt;
    }
    bytes.remove_prefix(k_MacTag.size() + 64 + 1);
    Hasher macHasher(secret);
    macHasher.Update(k_InstanceVerdictPredsMacDomain).Update(bytes);
    if (!DigestEqual(*k_Recorded, macHasher.GetDigest()))
    {
        return std::nullopt;
    }
    const auto k_NextLine = [&](std::string_view& line) -> bool
    {
        if (bytes.empty())
        {
            return false;
        }
        const size_t k_Nl = bytes.find('\n');
        if (k_Nl == std::string_view::npos)
        {
            return false;
        }
        line = bytes.substr(0, k_Nl);
        bytes.remove_prefix(k_Nl + 1);
        return true;
    };
    std::string_view line;
    if (!k_NextLine(line) || !line.starts_with("slot "))
    {
        return std::nullopt;
    }
    line.remove_prefix(5);
    const auto k_Slot = CacheInternal::ParseHex(line);
    if (!k_Slot || !DigestEqual(*k_Slot, slotKey))
    {
        return std::nullopt;
    }
    if (!k_NextLine(line) || !line.starts_with("units "))
    {
        return std::nullopt;
    }
    line.remove_prefix(6);
    if (line.empty())
    {
        return std::nullopt;
    }
    size_t count = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(line.data(), line.data() + line.size(), count);
    if (k_Ec != std::errc{} || k_Ptr != line.data() + line.size() || count > k_InstanceVerdictPredsUnitLimit)
    {
        return std::nullopt;
    }
    std::unordered_map<std::string, Digest> out;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i)
    {
        if (!k_NextLine(line) || !line.starts_with("u "))
        {
            return std::nullopt;
        }
        line.remove_prefix(2);
        const auto k_KeySv = TakeLengthPrefixed(line, k_InstanceVerdictPredsKeyLimit);
        if (!k_KeySv || k_KeySv->empty() || line.empty() || line.front() != ' ')
        {
            return std::nullopt;
        }
        line.remove_prefix(1);
        const auto k_Pred = CacheInternal::ParseHex(line);
        if (!k_Pred || *k_Pred == Digest{})
        {
            return std::nullopt;
        }
        if (!out.emplace(std::string(*k_KeySv), *k_Pred).second)
        {
            return std::nullopt;
        }
    }
    if (!bytes.empty())
    {
        return std::nullopt;
    }
    return out;
}

void RestoreInstanceVerdicts(const FileRequest& fileRequest, const FilePlan& filePlan, Program& program,
                             const BodySummaries* summaries)
{
    const auto k_RecheckEnv = TryEnvironmentValue("AGNI_INTERNAL_RECHECK_INSTANCES");
    const auto k_RecheckVal = (k_RecheckEnv && *k_RecheckEnv) ? **k_RecheckEnv : std::string{};
    if (summaries && summaries->m_Read && InstanceVerdictCacheEnabled() && k_RecheckVal != "fault" &&
        !program.m_Units.empty())
    {
        if (const auto k_Dir = InstanceVerdictCacheDirectory())
        {
            const bool k_Wp = filePlan.m_Optimize && GetO2Cgus() == O2Cgus::Whole;
            const bool k_Cui = fileRequest.m_OptLevel >= 2 && GetO2Cgus() == O2Cgus::Module;
            const bool k_Recheck = !k_RecheckVal.empty();
            const Digest k_SlotKey =
                ComputeInstanceVerdictSlotKey(summaries->m_Secret, program, k_Wp, k_Cui, k_Recheck);
            const std::string k_Base = ToHex(k_SlotKey);
            const Fs::path k_IverFile = *k_Dir / (k_Base + ".iver");
            auto preds = ReadUnitPredictions(summaries->m_Secret, *k_Dir, k_Base + ".iver.preds", k_SlotKey);
            if (!preds)
            {
                return;
            }
            if (auto prev = ReadInstanceVerdictCache(summaries->m_Secret, k_IverFile, k_InstanceVerdictMaxBytes);
                prev && DigestEqual(prev->m_SlotKey, k_SlotKey))
            {
                program.m_VerifiedInstanceUnitPredictions = std::move(*preds);
                std::set<Digest> passedVerdictKeys;
                for (const auto& ve : prev->m_Entries)
                {
                    if (ve.m_Passed && ve.m_VerdictKey != Digest{} && ve.m_TemplateDigest != Digest{} &&
                        ve.m_LayoutDigest != Digest{} && ve.m_ImplDigest != Digest{} && ve.m_ConstDigest != Digest{})
                    {
                        passedVerdictKeys.insert(ve.m_VerdictKey);
                    }
                }
                program.m_VerifiedInstanceVerdicts.reserve(prev->m_Entries.size());
                for (const auto& verdictEntry : prev->m_Entries)
                {
                    if (!verdictEntry.m_Passed || verdictEntry.m_VerdictKey == Digest{} ||
                        verdictEntry.m_TemplateDigest == Digest{} || verdictEntry.m_LayoutDigest == Digest{} ||
                        verdictEntry.m_ImplDigest == Digest{} || verdictEntry.m_ConstDigest == Digest{})
                    {
                        continue;
                    }
                    const bool k_DepsOk = std::ranges::all_of(verdictEntry.m_DepKeys,
                                                              [&](const Digest& dk)
                                                              {
                                                                  return passedVerdictKeys.contains(dk);
                                                              });
                    if (!k_DepsOk)
                    {
                        continue;
                    }
                    program.m_VerifiedInstanceVerdicts.emplace(verdictEntry.m_InstanceId,
                                                               Program::VerifiedInstanceVerdict{
                                                                   verdictEntry.m_VerdictKey,
                                                                   verdictEntry.m_TemplateDigest,
                                                                   verdictEntry.m_LayoutDigest,
                                                                   verdictEntry.m_ImplDigest,
                                                                   verdictEntry.m_ConstDigest,
                                                                   true,
                                                                   verdictEntry.m_IsAsync,
                                                               });
                }
            }
        }
    }
}
void RecordBodyWork(Timings& timings, const BodyCheckRunStats& bstats)
{
    timings.m_Counters.m_ParallelBodyTasks = bstats.m_Tasks;
    timings.m_Counters.m_ParallelBodyWorkers = bstats.m_Workers;
    timings.m_Counters.m_ParallelBodyFallbacks = bstats.m_Fallbacks;
}

[[nodiscard]]
auto CheckTypes(FileSession& session, const FilePlan& filePlan, ModuleLoad& modules, SnapshotPlan& snapshots,
                Program& program, BodySummaries* summaries, bool isExec) -> std::expected<void, SummaryStale>
{
    auto& timings = session.m_Timings;
    BodyCheckRunStats bodyStats;
    const auto k_Report = Progress::CurrentPassReport();
    bool stopped = false;
    ClearThreadBail();
    timings.BeginAttempt();
    timings.Measure("resolve_and_typecheck",
                    [&]
                    {
                        Check(program, isExec, &bodyStats, &k_Report);
                    });
    if (HasThreadBail())
    {
        stopped = true;
        ClearThreadBail();
    }
    if (stopped)
    {
        RecordBodyWork(timings, bodyStats);
        if ((modules.m_StdHydratedUnits <= 0 && modules.m_PkgHydratedUnits <= 0) || !program.m_SnapshotReclaimFailed)
        {
            if (summaries && summaries->m_Stale)
            {
                return std::unexpected(SummaryStale{});
            }
            SetThreadBail(ThreadBailKind::Stop);
            return {};
        }
    }
    if (summaries && summaries->m_Stale)
    {
        return std::unexpected(SummaryStale{});
    }
    if ((modules.m_StdHydratedUnits > 0 || modules.m_PkgHydratedUnits > 0) && program.m_SnapshotReclaimFailed)
    {
        ++timings.m_Snapshots.m_ReclaimFailed;
        timings.RecordReason("snapshot_outcome", "reclaim_failed");
        timings.RecordRetry("snapshot_reload");
        modules.ReloadFromSource(session, filePlan, snapshots, summaries, program);
        if (HasThreadBail() || program.m_Units.empty())
        {
            RecordBodyWork(timings, bodyStats);
            return {};
        }
        ClearThreadBail();
        timings.Measure("resolve_and_typecheck",
                        [&]
                        {
                            Check(program, isExec, &bodyStats, &k_Report);
                        });
        if (summaries && summaries->m_Stale)
        {
            ClearThreadBail();
            return std::unexpected(SummaryStale{});
        }
        if (HasThreadBail())
        {
            RecordBodyWork(timings, bodyStats);
            return {};
        }
    }
    RecordBodyWork(timings, bodyStats);
    const std::size_t k_TotalHydrated = modules.m_StdHydratedUnits + modules.m_PkgHydratedUnits;
    timings.m_Counters.m_ModulesChecked =
        program.m_Units.size() > k_TotalHydrated ? (program.m_Units.size() - k_TotalHydrated) : 0;
    return {};
}

auto LibraryHeader(const FileRequest& fileRequest, const FilePlan& filePlan, Source& source, const Program& program,
                   bool syntaxFailed) -> CHeader
{
    if (!filePlan.m_Library || syntaxFailed)
    {
        return {};
    }
    // RF2.a1 (D-C379): one root, one artifact kind; a library has no entry shim.
    for (const auto& f : program.m_Units[0]->m_Module.m_Functions)
    {
        if (f.m_Name == "main")
        {
            RecordFailure(source, Diagnostic{"E0005",
                                             "a --lib root must not define fn main (one root builds "
                                             "one artifact: drop main or build an executable)",
                                             f.m_Span, source.Locate(f.m_Span)});
            return {};
        }
    }
    // RF2.b1 (D-C382): generated from the checked program; written after the
    // link.
    if (!fileRequest.m_HeaderPath.empty())
    {
        return GenerateCHeader(program,
                               {fileRequest.m_HeaderPath.filename().string(), fileRequest.m_LibraryKind == "shared"});
    }

    return {};
}

[[nodiscard]]
auto CheckOwnership(Program& program, Source& source, Timings& timings) -> std::expected<void, SummaryStale>
{
    const auto k_Report = Progress::CurrentPassReport();
    timings.Measure("reference_loans",
                    [&]
                    {
                        // Test-only (R3d.5 contract test): AGNI_INTERNAL_BORROW_FACTS=<file> writes
                        // the borrow facts (borrow/facts.h) as JSON lines, also when the check
                        // fails.
                        const auto k_FactsEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
                        const auto k_FactsFile = k_FactsEnv ? *k_FactsEnv : std::optional<std::string>{};
                        ClearThreadBail();
                        if (!k_FactsFile)
                        {
                            CheckBorrows(program, timings.m_Counters.m_BorrowWork, false, nullptr, &k_Report);
                            return;
                        }
                        BorrowFacts facts;
                        CheckBorrows(program, timings.m_Counters.m_BorrowWork, false, &facts, &k_Report);
                        WriteBorrowFacts(*k_FactsFile, facts, source);
                    });
    if (HasThreadBail() || !source.m_Diagnostics.empty())
    {
        return {};
    }
    const auto k_Collected = timings.Measure("post_borrow_surfaces",
                                             [&]
                                             {
                                                 return CollectConsumedSurfaces(program);
                                             });
    if (!k_Collected)
    {
        std::fprintf(stderr, "internal error: %s\n", k_Collected.error().c_str());
        std::fflush(stderr);
        std::abort();
    }
    const auto k_Verified =
        timings.Measure("post_borrow_verify",
                        [&]
                        {
                            program.m_InterfaceSurfaces.reset();
                            if (program.m_BodySummaries && program.m_BodySummaries->m_SkippedUnits > 0)
                            {
                                if (const auto k_Precomputed =
                                        PrecomputeInterfaceSurfaces(program, FrontendWorkers(program.m_Units.size()));
                                    !k_Precomputed)
                                {
                                    std::fprintf(stderr, "internal error: %s\n", k_Precomputed.error().c_str());
                                    std::fflush(stderr);
                                    std::abort();
                                }
                            }
                            return VerifyPostBorrowSurfaces(program);
                        });
    if (!k_Verified)
    {
        return std::unexpected(SummaryStale{});
    }
    // R9 step 4: the async state-machine layout needs the checked, borrow-checked
    // bodies.
    const bool k_Pinned = timings.Measure("async_transform",
                                          [&]
                                          {
                                              if (!ReportPinning(program, source))
                                              {
                                                  return false;
                                              }
                                              AsyncTransform(program, false, k_Report.m_Work);
                                              return true;
                                          });
    if (!k_Pinned || HasThreadBail() || !source.m_Diagnostics.empty())
    {
        return {};
    }
    if (!ValidateDeclaredLinkLibraries(program))
    {
        return {};
    }
    return {};
}

void PublishCheckedStd(const ModuleLoad& modules, SnapshotPlan& snapshots, Program& program, Timings& timings)
{
    // Phase 8A: best-effort atomic publish/merge of checked `shipped_std` units
    // into
    // `<std_cache>/snapshot/<ctx_key>.agnimod` whenever any `shipped_std` unit was
    // checked fresh (zero write cost when all imported stdlib units hit the
    // snapshot!).
    if (snapshots.m_StdSnapshotWant && !modules.m_DeclOnlyStd && !snapshots.m_StdRootCanon.empty() &&
        snapshots.m_StdCache && snapshots.m_StdCache->Enabled() && program.m_PhasesComplete &&
        program.m_BorrowsChecked && !program.m_Units.empty() && !program.m_Units[0]->m_ShippedStd)
    {
        std::size_t totalStd = 0;
        for (std::size_t i = 1; i < program.m_Units.size(); ++i)
        {
            if (program.m_Units[i]->m_ShippedStd)
            {
                ++totalStd;
            }
        }
        if (totalStd > modules.m_StdHydratedUnits)
        {
            timings.Measure("std_snapshot_write",
                            [&]
                            {
                                snapshots.m_StdCache->PublishSnapshot(snapshots.m_StdSnapKey,
                                                                      snapshots.m_StdSnapCtxDigest, program,
                                                                      snapshots.m_StdRootCanon);
                            });
        }
    }
}
} // namespace

auto CheckFileProgram(FileSession& session, const FilePlan& filePlan, ModuleLoad& modules, SnapshotPlan& snapshots,
                      Program& program, BodySummaries* summaries, FileCheckOptions options)
    -> std::expected<CHeader, SummaryStale>
{
    if (HasThreadBail() || program.m_Units.empty())
    {
        return {};
    }
    auto& active = session.m_Active;
    auto& checks = session.m_Checks;
    active = "types";
    program.m_LibraryBuild = filePlan.m_Library;
    program.m_ExecutableBuild = options.m_Executable;
    RestoreInstanceVerdicts(session.m_FileRequest, filePlan, program, summaries);
    if (const auto k_TypesOk =
            CheckTypes(session, filePlan, modules, snapshots, program, summaries, options.m_Executable);
        !k_TypesOk)
    {
        return std::unexpected(k_TypesOk.error());
    }
    if (HasThreadBail())
    {
        return {};
    }
    CHeader header;
    WithMergedDiagnostics(session.m_Source, program.m_Units,
                          [&]
                          {
                              header = LibraryHeader(session.m_FileRequest, filePlan, session.m_Source, program,
                                                     options.m_SyntaxFailed);
                          });
    if (HasThreadBail() || (!session.m_Source.m_Diagnostics.empty() && !options.m_SyntaxFailed))
    {
        return {};
    }
    if (options.m_SyntaxFailed)
    {
        // Types covered only what parsed: `partial` (a type error there makes it
        // `failed`, above); an incomplete file is never borrow-checked or lowered
        // (D227, D267).
        checks[active] = "partial";
        active.clear();
        return {};
    }
    checks[active] = "passed";
    active = "ownership";

    if (const auto k_OwnershipOk = CheckOwnership(program, session.m_Source, session.m_Timings); !k_OwnershipOk)
    {
        return std::unexpected(k_OwnershipOk.error());
    }
    if (HasThreadBail() || !session.m_Source.m_Diagnostics.empty())
    {
        return {};
    }
    PublishCheckedStd(modules, snapshots, program, session.m_Timings);
    checks[active] = "passed";
    active.clear();
    return header;
}
} // namespace Agni
