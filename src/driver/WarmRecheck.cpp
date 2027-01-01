#include "driver/WarmRecheck.hpp"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/PassReport.hpp"
#include "analysis/ModuleAdmission.hpp"
#include "analysis/Recheck.hpp"
#include "AnalysisSession.hpp"
#include "backend/IrFailure.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/Hash.hpp"
#include "borrow/Check.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Products.hpp"
#include "Daemon.hpp"
#include "daemon/DaemonCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/ModuleLoad.hpp"
#include "driver/PartitionStrategy.hpp"
#include "driver/PinningReport.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "Noop.hpp"
#include "partition/CodegenUnits.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "Progress.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "support/Fingerprint.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "Target.hpp"
#include "transform/AsyncTransform.hpp"

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
auto WarmEligibilityReason(const FileRequest& fileRequest, const FilePlan& filePlan, const Module& module,
                           RecheckOptions options) -> std::string_view
{
    if (!DaemonIsServerProcess())
    {
        return "not_daemon";
    }
    if (fileRequest.m_Command != "build" && fileRequest.m_Command != "check")
    {
        return "unsupported_command";
    }
    if (options.m_SyntaxFailed)
    {
        return "syntax_failed";
    }
    if (fileRequest.m_NoIncremental)
    {
        return "no_incremental";
    }
    if (options.m_Retry)
    {
        return "summary_retry";
    }
    if (options.m_Fault != IrFault::None)
    {
        return "ir_fault";
    }
    if (filePlan.m_Library)
    {
        return "library";
    }
    if (fileRequest.m_BenchBuild)
    {
        return "bench";
    }
    if (fileRequest.m_TestBuild)
    {
        const auto k_WarmTest = TryEnvironmentValue("AGNI_EXPERIMENTAL_WARM_TEST");
        if (!k_WarmTest || !*k_WarmTest || **k_WarmTest != "1")
        {
            return "test_or_bench";
        }
    }
    if (fileRequest.m_EmitLlvm || fileRequest.m_EmitObj)
    {
        return "emit_artifact";
    }
    if (fileRequest.WantsOptInspection())
    {
        return "opt_report";
    }
    if (!fileRequest.m_LayoutPath.empty())
    {
        return "layout_dump";
    }
    if (fileRequest.m_LintCheck || fileRequest.m_DocCheck || fileRequest.m_CheckConventions || fileRequest.m_DocCommand)
    {
        return "lint_or_doc";
    }
    if (filePlan.m_Fuzzer)
    {
        return "fuzzer";
    }
    if (!fileRequest.m_PanicGate.m_Entries.empty() || !fileRequest.m_PanicGate.m_AllowlistPath.empty())
    {
        return "panic_gate";
    }
    if (!fileRequest.m_TestModulesPath.empty() && !fileRequest.m_TestBuild)
    {
        return "test_modules";
    }
    if (const auto k_Env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS"); k_Env && *k_Env)
    {
        return "borrow_facts";
    }
    if (!module.m_Embeds.empty())
    {
        return "root_embeds";
    }
    const bool k_RootHasAsync = std::any_of(module.m_Functions.begin(), module.m_Functions.end(),
                                            [](const Function& f)
                                            {
                                                return f.m_AsyncFunction;
                                            });
    if (k_RootHasAsync)
    {
        return "root_async";
    }
    const bool k_RootHasConds = !module.m_TargetConditions.empty() || !module.m_ConditionBlocks.empty() ||
                                std::any_of(module.m_Imports.begin(), module.m_Imports.end(),
                                            [](const Import& imp)
                                            {
                                                return !imp.m_TargetConditions.empty();
                                            });
    if (k_RootHasConds)
    {
        return "root_target_conds";
    }
    return {};
}

auto BuildWarmKey(const FileRequest& fileRequest, const FilePlan& filePlan, const BuildIdentity& buildIdentity,
                  const Source& source) -> std::string
{
    Hasher kh;
    kh.Update("agni-warm-program-4\n");
    const auto k_AddField = [&](std::string_view v)
    {
        kh.Update(std::to_string(v.size())).Update(":").Update(v).Update("\n");
    };
    k_AddField(filePlan.m_BackendKey);
    k_AddField(source.m_Path);
    k_AddField(fileRequest.m_ModuleRoot.string());
    k_AddField(fileRequest.m_StdRoot.string());
    k_AddField(filePlan.m_Selected->m_Name);
    k_AddField(TargetDescriptionJson(*filePlan.m_Selected));
    k_AddField(BuildConditionsKey(filePlan.m_Build));
    std::string profilesKey;
    for (const auto& p : filePlan.m_Build.m_Profiles)
    {
        profilesKey += p;
        profilesKey += ',';
    }
    k_AddField(profilesKey);
    k_AddField(filePlan.m_Build.m_ResolvedCpu);
    k_AddField(filePlan.m_Build.m_ResolvedFeatures);
    k_AddField(filePlan.m_SourcePlan ? filePlan.m_SourcePlan->m_Identity : std::string());
    k_AddField(fileRequest.m_Command);
    k_AddField(std::to_string(buildIdentity.m_Request.m_BorrowWorkScale));
    k_AddField(std::to_string(ErrorLimit()));
    k_AddField(filePlan.m_Option);
    k_AddField(O2CgusName(GetO2Cgus()));
    k_AddField(GetInstancePlacement() == InstancePlacement::Owned ? "owned" : "copies");
    k_AddField(filePlan.m_DebugName);
    k_AddField(filePlan.m_RemapText);
    k_AddField(fileRequest.m_TraceResources ? "1" : "0");
    // P08: separate test/bench warm domains and bind test-module membership by content, never temp path.
    k_AddField(fileRequest.m_TestBuild ? "test_build:1" : "test_build:0");
    k_AddField(fileRequest.m_BenchBuild ? "bench_build:1" : "bench_build:0");
    if (!fileRequest.m_TestModulesPath.empty())
    {
        auto modList = TryReadWholeFile(fileRequest.m_TestModulesPath);
        k_AddField(modList ? HashHex(*modList) : std::string("missing_test_modules"));
    }
    else
    {
        k_AddField("no_test_modules");
    }
    k_AddField(filePlan.m_SanitizeKey);
    k_AddField(filePlan.m_UnsafeChecksKey);
    k_AddField(filePlan.m_LtoKey);
    std::error_code cacheEc;
    const auto k_AbsCache = Fs::absolute(fileRequest.m_CacheRoot, cacheEc);
    k_AddField((cacheEc ? fileRequest.m_CacheRoot : k_AbsCache).lexically_normal().string());
    const auto k_StdCacheEnv = TryAgniEnv("STD_CACHE");
    k_AddField((k_StdCacheEnv && *k_StdCacheEnv) ? **k_StdCacheEnv : "");
    const auto k_SumEnv = TryEnvironmentValue("AGNI_INTERNAL_SUMMARIES");
    k_AddField((k_SumEnv && *k_SumEnv) ? **k_SumEnv : "");
    const auto k_SmallEnv = TryEnvironmentValue("AGNI_INTERNAL_BORROW_SMALL");
    k_AddField((k_SmallEnv && *k_SmallEnv) ? **k_SmallEnv : "");
    k_AddField(filePlan.m_DevSharedDepsActive ? "dev_shared_deps=1" : "dev_shared_deps=0");
    if (!fileRequest.m_SharedDepPackages.empty())
    {
        std::string sharedTag = "shared_dep_pkgs:";
        for (const auto& pkg : fileRequest.m_SharedDepPackages)
        {
            sharedTag += pkg;
            sharedTag.push_back(',');
        }
        k_AddField(sharedTag);
    }
    if (!fileRequest.m_TestFilter.empty())
    {
        k_AddField("test_filter:" + fileRequest.m_TestFilter);
    }
    return kh.GetHexDigest();
}

void AppendNonRootWarnings(Source& rootSrc, const WarmProgramEntry& entry)
{
    for (std::size_t i = 1; i < entry.m_UnitWarnings.size(); ++i)
    {
        if (!entry.m_UnitWarnings[i].empty())
        {
            rootSrc.m_Warnings.insert(rootSrc.m_Warnings.end(), entry.m_UnitWarnings[i].begin(),
                                      entry.m_UnitWarnings[i].end());
        }
    }
    if (!entry.m_ExtraNonRootWarnings.empty())
    {
        rootSrc.m_Warnings.insert(rootSrc.m_Warnings.end(), entry.m_ExtraNonRootWarnings.begin(),
                                  entry.m_ExtraNonRootWarnings.end());
    }
}

auto ReturnWarmCandidate(WarmProgramLease& lease, bool rootWasInstalled) -> bool
{
    auto& cand = lease.m_Entry;
    if (DaemonIsRequestCancelled())
    {
        cand.reset();
        lease.m_Pin.Release();
        return false;
    }
    if (!cand || !cand->m_Program || !cand->m_RootSource || cand->m_Program->m_Units.empty() ||
        cand->m_Program->m_PartitionMutatedAsync || cand->m_Program->m_InstancesForgotten ||
        cand->m_Program->m_ReclaimFailed || cand->m_Program->m_SnapshotReclaimFailed)
    {
        cand.reset();
        lease.m_Pin.Release();
        return false;
    }
    if (!rootWasInstalled && !cand->m_RootStubbed && !cand->m_Program->m_PhasesComplete)
    {
        cand.reset();
        lease.m_Pin.Release();
        return false;
    }
    for (std::size_t i = 1; i < cand->m_Program->m_Units.size(); ++i)
    {
        if (!cand->m_Program->m_Units[i]->m_Source->m_Diagnostics.empty())
        {
            cand.reset();
            lease.m_Pin.Release();
            return false;
        }
    }
    if (rootWasInstalled)
    {
        ForgetRootChecking(*cand->m_Program);
        if (cand->m_Program->m_InstancesForgotten || cand->m_Program->m_ReclaimFailed ||
            cand->m_Program->m_SnapshotReclaimFailed)
        {
            cand.reset();
            lease.m_Pin.Release();
            return false;
        }
        auto& rootUnit = *cand->m_Program->m_Units[0];
        Module cleanStub;
        cleanStub.m_Name = std::move(rootUnit.m_Module.m_Name);
        cleanStub.m_Imports = std::move(rootUnit.m_Module.m_Imports);
        rootUnit.m_Module = std::move(cleanStub);
        rootUnit.m_InactiveSpans.clear();
        rootUnit.m_ImplicitImportUses.clear();
        rootUnit.m_Source = cand->m_RootSource.get();
        cand->m_RootStubbed = true;
    }
    else
    {
        cand->m_Program->m_Units[0]->m_Source = cand->m_RootSource.get();
    }
    cand->m_Program->m_BodySummaries = nullptr;
    return DaemonPublishWarmProgram(std::move(lease));
}

} // namespace

auto UnitHasSkippedBody(const Unit& unit) -> bool
{
    return std::any_of(unit.m_Module.m_Functions.begin(), unit.m_Module.m_Functions.end(),
                       [](const Function& f)
                       {
                           return f.m_SummarySkipped;
                       });
}

// Phase 4A + 6B + 7A: Attempt daemon warm incremental recheck against a cached
// checked Program for root-only edits, ANY user non-root plain-body edits, or
// zero-dirty rechecks. On any root or non-root error BEFORE `partition()`,
// scrub/roll back partial state and return the clean baseline to
// `WarmProgramCache` so `edit -> error -> fix` stays warm
// (`modules_checked == 1`).

auto TryWarmRecheck(FileSession& session, const FilePlan& filePlan, const BuildIdentity& buildIdentity, Module& module,
                    RecheckOptions options) -> WarmRecheck
{
    const auto& fileRequest = session.m_FileRequest;
    auto& source = session.m_Source;
    auto& active = session.m_Active;
    auto& checks = session.m_Checks;
    auto& timings = session.m_Timings;
    WarmRecheck warm;
    DaemonNoteTransientBytes(source.m_Text.size());
    const std::string_view k_IneligibleReason = WarmEligibilityReason(fileRequest, filePlan, module, options);
    warm.m_Eligible = k_IneligibleReason.empty();
    if (!warm.m_Eligible)
    {
        warm.m_IneligibleReason = std::string(k_IneligibleReason);
        return warm;
    }
    warm.m_Key = BuildWarmKey(fileRequest, filePlan, buildIdentity, source);
    auto lease = DaemonAcquireWarmProgram(warm.m_Key);
    warm.m_Generation = lease.m_Generation;
    if (!lease.m_Entry)
    {
        warm.m_MissReason = "cache_miss";
        return warm;
    }
    auto& candidate = lease.m_Entry;
    const std::size_t k_ValWorkers = fileRequest.m_Jobs ? fileRequest.m_Jobs : DefaultWorkers(64);
    WarmProgramDiff diff;
    bool blockerClear = true;
    timings.Measure(
        "load_modules",
        [&]
        {
            if (DaemonDiffWarmProgram(*candidate, source, SourceSizeLimit(), k_ValWorkers, diff) && diff.m_RootDirty)
            {
                blockerClear =
                    RootBlocker(*candidate->m_Program, module, filePlan.m_SourcePlan.get(), source.m_Text.size())
                        .empty();
            }
        });
    if (!diff.m_Usable)
    {
        warm.m_MissReason = "diff_unusable";
        lease = WarmProgramLease{};
        return warm;
    }
    {
        for (const auto& [k_U, k_St, k_RefNs] : diff.m_RefreshedStamps)
        {
            if (k_U >= 1 && k_U - 1 < candidate->m_NonRootStamps.size())
            {
                candidate->m_NonRootStamps[k_U - 1].m_Stat = k_St;
                candidate->m_NonRootStamps[k_U - 1].m_StoredAtNs = k_RefNs;
            }
        }
        if (candidate->m_UnitWarnings.size() != candidate->m_Program->m_Units.size())
        {
            candidate->m_UnitWarnings.resize(candidate->m_Program->m_Units.size());
        }
        if (diff.m_RootDirty && !blockerClear)
        {
            // Non-root units & probes remain valid; only the root's
            // imports/name/budgets differed. Keep the untouched warm baseline for the
            // next request.
            warm.m_MissReason = "root_blocker";
            if (ReturnWarmCandidate(lease, false))
            {
                ++warm.m_Generation;
            }
        }
        else if (!diff.m_RootDirty && diff.m_DirtyNonRoot.empty())
        {
            // Zero units changed (e.g. repeated `agni check` or `touch` on non-root).
            candidate->m_Program->m_Units[0]->m_Source = &source;
            checks["syntax"] = "passed";
            checks["types"] = "passed";
            checks["ownership"] = "passed";
            active.clear();
            timings.m_Counters.m_ModulesChecked = 0;
            source.m_Warnings = candidate->m_UnitWarnings[0];
            AppendNonRootWarnings(source, *candidate);
            warm.m_Cached = std::move(lease.m_Entry);
            warm.m_Pin = std::move(lease.m_Pin);
            warm.m_Reused = true;
            DaemonNoteCacheHit();
        }
        else
        {
            // Phase 7A: If any non-root user units changed, attempt isolated
            // plain-body recheck first (preserves clean baseline on
            // syntax/interface/check error!).
            bool nonRootOk = true;
            std::vector<std::size_t> checkedNonRoot;
            if (!diff.m_DirtyNonRoot.empty())
            {
                candidate->m_Program->m_Units[0]->m_Source = &source;
                std::vector<DirtyUnitInput> dirtyInputs;
                dirtyInputs.reserve(diff.m_DirtyNonRoot.size());
                for (auto& d : diff.m_DirtyNonRoot)
                {
                    DirtyUnitInput inp;
                    inp.m_UnitIndex = d.m_UnitIndex;
                    inp.m_SourceText = std::move(d.m_SourceText);
                    if (d.m_Stat.m_FileIdLo != 0 || d.m_Stat.m_FileIdHi != 0)
                    {
                        inp.m_ReadStat = d.m_Stat;
                    }
                    dirtyInputs.push_back(std::move(inp));
                }
                double nrResolveMs = 0.0;
                double nrBorrowMs = 0.0;
                const auto k_Report = Progress::CurrentPassReport();
                const auto k_Nr =
                    RecheckNonRootBodies(*candidate->m_Program, dirtyInputs, options.m_Executable,
                                         timings.m_Counters.m_BorrowWork, &nrResolveMs, &nrBorrowMs, &k_Report);
                if (k_Nr.m_SyntaxOrCheckError)
                {
                    if (diff.m_RootDirty)
                    {
                        // Both root and non-root changed: fall back cleanly so full
                        // check produces exact `--no-daemon` diagnostics & phase order
                        // while preserving the rolled-back warm baseline in cache.
                        source.m_Diagnostics.clear();
                        warm.m_MissReason = "non_root_fallback";
                        if (ReturnWarmCandidate(lease, false))
                        {
                            ++warm.m_Generation;
                        }
                        nonRootOk = false;
                    }
                    else
                    {
                        // Dirty non-root unit had a type/borrow error; diagnostics are
                        // in `source.diagnostics` and `candidate->program` was rolled
                        // back!
                        checks["syntax"] = "passed";
                        if (k_Nr.m_FailedInBorrow)
                        {
                            checks["types"] = "passed";
                            active = "ownership";
                        }
                        else
                        {
                            active = "types";
                        }
                        warm.m_MissReason = "non_root_fallback";
                        if (ReturnWarmCandidate(lease, false))
                        {
                            ++warm.m_Generation;
                        }
                        return warm;
                    }
                }
                else if (!k_Nr.m_Applied || k_Nr.m_FallbackFull)
                {
                    // Declaration/interface/side-effect change or syntax error: keep
                    // the untouched warm baseline in cache and fall back to full check.
                    warm.m_MissReason = "non_root_fallback";
                    if (ReturnWarmCandidate(lease, false))
                    {
                        ++warm.m_Generation;
                    }
                    nonRootOk = false;
                }
                else
                {
                    timings.m_Stages["resolve_and_typecheck"] += nrResolveMs;
                    timings.m_Stages["reference_loans"] += nrBorrowMs;
                    checkedNonRoot = k_Nr.m_CheckedUnits;
                    for (const std::size_t k_U : checkedNonRoot)
                    {
                        candidate->m_UnitWarnings[k_U] = candidate->m_Program->m_Units[k_U]->m_Source->m_Warnings;
                        if (k_U < candidate->m_UnitHadSkippedBodies.size() &&
                            !UnitHasSkippedBody(*candidate->m_Program->m_Units[k_U]))
                        {
                            candidate->m_UnitHadSkippedBodies[k_U] = 0;
                        }
                    }
                }
            }

            if (nonRootOk && !diff.m_RootDirty)
            {
                // Pure non-root plain-body hit: root (`units[0]`) did NOT change!
                // Validate pinning before publishing ownership success.
                checks["syntax"] = "passed";
                checks["types"] = "passed";
                active = "ownership";
                ClearThreadBail();
                const bool k_PinningOk = timings.Measure("reference_loans",
                                                         [&]
                                                         {
                                                             return ReportPinning(*candidate->m_Program, source);
                                                         });
                if (HasThreadBail() || !k_PinningOk)
                {
                    warm.m_MissReason = "non_root_fallback";
                    lease = WarmProgramLease{};
                    return warm;
                }
                checks["ownership"] = "passed";
                active.clear();
                timings.m_Counters.m_ModulesChecked = checkedNonRoot.size();
                source.m_Warnings = candidate->m_UnitWarnings[0];
                AppendNonRootWarnings(source, *candidate);
                warm.m_DirtyUnits = std::move(checkedNonRoot);
                warm.m_Cached = std::move(lease.m_Entry);
                warm.m_Pin = std::move(lease.m_Pin);
                warm.m_Reused = true;
                DaemonNoteCacheHit();
            }
            else if (nonRootOk && diff.m_RootDirty)
            {
                // If non-root units were also updated, refresh their stamps & caches so
                // `ReturnWarmCandidate` remains consistent if root recheck fails.
                bool stampsOk = true;
                for (const std::size_t k_U : checkedNonRoot)
                {
                    if (k_U >= 1 && k_U - 1 < candidate->m_NonRootStamps.size())
                    {
                        if (!DaemonCaptureSingleWarmStamp(*candidate->m_Program->m_Units[k_U], SourceSizeLimit(),
                                                          candidate->m_NonRootStamps[k_U - 1]))
                        {
                            stampsOk = false;
                        }
                    }
                    if (k_U < candidate->m_UnitInputs.size())
                    {
                        candidate->m_UnitInputs[k_U] =
                            UnitInputDigest(*candidate->m_Program, k_U, &timings.m_Counters.m_BytesHashed);
                    }
                    if (k_U < candidate->m_SourceFingerprints.size())
                    {
                        candidate->m_SourceFingerprints[k_U] =
                            Fingerprint(candidate->m_Program->m_Units[k_U]->m_Source->m_Text);
                    }
                    if (k_U < candidate->m_SourceDigests.size())
                    {
                        candidate->m_SourceDigests[k_U] =
                            ProductDigest(candidate->m_Secret, candidate->m_Program->m_Units[k_U]->m_Source->m_Text);
                    }
                }
                checks["syntax"] = "passed";
                active = "types";
                std::vector<Span> inactive;
                bool rootInstalled = false;
                bool needsFull = false;
                bool stopped = false;
                ClearThreadBail();
                // Run prepare_root BEFORE forget_root_checking so an invalid
                // `@target::...` error in root leaves `candidate->program`
                // completely untouched!
                PrepareRoot(source, module, filePlan.m_SourcePlan.get(), filePlan.m_Build, inactive);
                if (HasThreadBail())
                {
                    stopped = true;
                }
                else
                {
                    ForgetRootChecking(*candidate->m_Program);
                    InstallRoot(*candidate->m_Program, source, std::move(module), std::move(inactive));
                    rootInstalled = true;
                    if (!RefuseStdOnly(*candidate->m_Program->m_Units[0]))
                    {
                        stopped = true;
                    }
                    else
                    {
                        const auto k_Report = Progress::CurrentPassReport();
                        timings.Measure("resolve_and_typecheck",
                                        [&]
                                        {
                                            RecheckRoot(*candidate->m_Program, options.m_Executable, needsFull,
                                                        &k_Report);
                                        });
                    }
                }
                if (HasThreadBail())
                {
                    stopped = true;
                    ClearThreadBail();
                }
                bool nonRootDiag = false;
                for (std::size_t i = 1; i < candidate->m_Program->m_Units.size(); ++i)
                {
                    if (!candidate->m_Program->m_Units[i]->m_Source->m_Diagnostics.empty())
                    {
                        nonRootDiag = true;
                        break;
                    }
                }
                const bool k_HitBudget = std::any_of(source.m_Diagnostics.begin(), source.m_Diagnostics.end(),
                                                     [](const Diagnostic& d)
                                                     {
                                                         return d.m_Code == "E0002";
                                                     });
                if (candidate->m_Program->m_SnapshotReclaimFailed)
                {
                    needsFull = true;
                }
                if (stopped && !needsFull && !nonRootDiag && !k_HitBudget)
                {
                    warm.m_MissReason = "root_recheck_fallback";
                    if (stampsOk)
                    {
                        if (ReturnWarmCandidate(lease, rootInstalled))
                        {
                            ++warm.m_Generation;
                        }
                    }
                    else
                    {
                        lease = WarmProgramLease{};
                    }
                    return warm;
                }
                if (!stopped && !needsFull && !nonRootDiag && !k_HitBudget)
                {
                    checks["types"] = "passed";
                    active = "ownership";
                    bool ownershipFailed = false;
                    ClearThreadBail();
                    const auto k_Report = Progress::CurrentPassReport();
                    timings.Measure("reference_loans",
                                    [&]
                                    {
                                        CheckBorrows(*candidate->m_Program, timings.m_Counters.m_BorrowWork, true,
                                                     nullptr, &k_Report);
                                    });
                    if (HasThreadBail() || !source.m_Diagnostics.empty())
                    {
                        ownershipFailed = true;
                    }
                    else if (!ReportPinning(*candidate->m_Program, source))
                    {
                        warm.m_MissReason = "root_recheck_fallback";
                        if (stampsOk)
                        {
                            if (ReturnWarmCandidate(lease, true))
                            {
                                ++warm.m_Generation;
                            }
                        }
                        else
                        {
                            lease = WarmProgramLease{};
                        }
                        return warm;
                    }
                    else
                    {
                        AsyncTransform(*candidate->m_Program, true, k_Report.m_Work);
                        if (HasThreadBail() || !source.m_Diagnostics.empty())
                        {
                            ownershipFailed = true;
                        }
                    }
                    if (ownershipFailed)
                    {
                        warm.m_MissReason = "root_recheck_fallback";
                        if (stampsOk)
                        {
                            if (ReturnWarmCandidate(lease, true))
                            {
                                ++warm.m_Generation;
                            }
                        }
                        else
                        {
                            lease = WarmProgramLease{};
                        }
                        SetThreadBail(ThreadBailKind::Stop);
                        return warm;
                    }
                    checks["ownership"] = "passed";
                    active.clear();
                    candidate->m_RootStubbed = false;
                    candidate->m_UnitWarnings[0] = source.m_Warnings;
                    AppendNonRootWarnings(source, *candidate);
                    warm.m_RootDirty = true;
                    warm.m_DirtyUnits.push_back(0);
                    warm.m_DirtyUnits.insert(warm.m_DirtyUnits.end(), checkedNonRoot.begin(), checkedNonRoot.end());
                    timings.m_Counters.m_ModulesChecked = warm.m_DirtyUnits.size();
                    warm.m_Cached = std::move(lease.m_Entry);
                    warm.m_Pin = std::move(lease.m_Pin);
                    warm.m_Reused = true;
                    module = Module{};
                    DaemonNoteCacheHit();
                }
                else
                {
                    // Fall back cleanly to a full load + check from the freshly parsed
                    // root.
                    source.m_Diagnostics.clear();
                    source.m_Warnings.clear();
                    checks["types"] = "not_run";
                    active = "syntax";
                    warm.m_MissReason = "root_recheck_fallback";
                    lease = WarmProgramLease{};
                    const auto k_FreshTokens = Lex(source);
                    ParseOptions parseOptions;
                    parseOptions.m_LanguageMode = fileRequest.m_LanguageMode;
                    module = Parse(source, k_FreshTokens, parseOptions);
                    if (!HasThreadBail())
                    {
                        AppendTestImports(filePlan, module);
                    }
                }
            }
        }
    }

    return warm;
}
} // namespace Agni
