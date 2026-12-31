#include "lsp/DocumentsInternal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/ModuleAdmission.hpp"
#include "analysis/Recheck.hpp"
#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "AnalysisSession.hpp"
#include "AsyncChecks.hpp"
#include "base/Cancellation.hpp"
#include "borrow/Check.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "doc/Check.hpp"
#include "lint/Lint.hpp"
#include "LintPolicy.hpp"
#include "lsp/Documents.hpp"
#include "lsp/internal/ProjectContext.hpp"
#include "lsp/Positions.hpp"
#include "lsp/storage/CheckedDependencies.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "modules/Discovery.hpp"
#include "modules/LoadObserver.hpp"
#include "modules/SnapshotProvider.hpp"
#include "platform/Environment.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "support/GeneratedSourceTree.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Selection.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::Lsp
{
namespace
{
// Test-only hold (history.md#lsp): AGNI_INTERNAL_ANALYSIS_STALL="<file
// name>:<ms>[:<poll>]" keeps the analysis of that document running for at least
// <ms> (it still stops at once on cancellation), so the cancellation tests need
// no build-speed-dependent fixture. Without <poll> the hold is at the start of
// every analysis; with it, once per process at the <poll>th cancellation poll
// of the first root recheck after the new root is installed (1 = its first
// declaration), which puts a cancel inside a recheck. AGNI_INTERNAL_PROBE_STALL
// uses the same forms for probes, including prewarms. Its optional poll applies
// only to the first probe recheck. Unset in normal use.
struct StallSpec
{
    long m_Millis = 0;
    long m_Poll = 0; // 0: at the start
};

auto ReadStallSpec(const Fs::path& path, bool probing) -> std::optional<StallSpec>
{
    static const std::string k_Analysis =
        TryEnvironmentValue("AGNI_INTERNAL_ANALYSIS_STALL").value_or(std::nullopt).value_or(std::string());
    static const std::string k_Probe =
        TryEnvironmentValue("AGNI_INTERNAL_PROBE_STALL").value_or(std::nullopt).value_or(std::string());
    const std::string& spec = probing ? k_Probe : k_Analysis;
    const auto k_First = spec.find(':');
    const auto k_Last = spec.rfind(':');
    if (k_Last == std::string::npos || spec.substr(0, k_First) != path.filename().string())
    {
        return std::nullopt;
    }
    StallSpec found;
    found.m_Millis = std::clamp(std::strtol(spec.c_str() + k_First + 1, nullptr, 10), 0L, 60000L);
    if (k_Last != k_First)
    {
        found.m_Poll = std::max(1L, std::strtol(spec.c_str() + k_Last + 1, nullptr, 10));
    }
    return found;
}

auto HoldsBegunCounter() -> std::atomic<int64_t>&
{
    static std::atomic<int64_t> holdsBegun{0};
    return holdsBegun;
}

void HoldFor(long millis)
{
    const auto k_Deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(millis);
    while (std::chrono::steady_clock::now() < k_Deadline)
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

auto PathBytes(const Fs::path& path) -> std::string
{
    const auto k_Text = path.generic_u8string();
    return {k_Text.begin(), k_Text.end()};
}

enum class Recheck
{
    Refused,
    Rerun,
    Complete,
    Stopped,
    Cancelled
};

// The root recheck (D241): when the rules allow, `base`'s program takes the new
// root `module` in place of its units[0] and checks only that unit. Refused:
// nothing changed, the full analysis runs on (reason in result.fallback).
// Rerun: the program changed but the result may differ from a full analysis's,
// which must run from scratch (reason in `rerun`).
auto Recheck(Analysis& result, Analysis& base, Module& module, const ProjectContext& context, const BuildConfig& build,
             const SourceProvider& overlays, bool syntaxFailed, bool trustDisk, std::string& rerun) -> Recheck
{
    const auto& target = *build.m_Target;
    auto& source = *result.m_Source;
    const auto k_Refuse = [&](std::string reason)
    {
        result.m_Fallback = std::move(reason);
        return Recheck::Refused;
    };
    if (!base.m_Reusable || !base.m_Program || base.m_Program->m_Units.empty())
    {
        return k_Refuse("not reusable");
    }
    auto& program = *base.m_Program;
    if (base.m_Target != target.m_Name || program.m_Target != &target ||
        program.m_Build.m_TestBuild != build.m_TestBuild)
    {
        return k_Refuse("target");
    }
    if (base.m_LanguageMode != result.m_LanguageMode)
    {
        return k_Refuse("language mode");
    }
    // L4: only the loader reads `@build::embed` files (package-root check, input
    // record).
    if (!module.m_Embeds.empty())
    {
        return k_Refuse("embed");
    }
    if (base.m_Project != result.m_Project)
    {
        return k_Refuse("project");
    }
    if (auto why = BaseBlocker(program, base.m_Origins, overlays, trustDisk); !why.empty())
    {
        if (PollCancellationNonThrowing())
        {
            RecordThreadCancelled();
            return Recheck::Cancelled;
        }
        return k_Refuse(std::move(why));
    }
    if (auto why = RootBlocker(program, module, context.m_Plan.get(), source.m_Text.size()); !why.empty())
    {
        return k_Refuse(std::move(why));
    }
    // Committed: the base's program changes from here. A cancelled recheck leaves
    // it reusable (forget_root_checking runs again first); anything else retires
    // it. Until the program is taken, its root points back at the base's own text
    // and index. A probe's references moved from the base go back with it (the
    // next recheck reads only the other units' ones).
    struct Hold
    {
        Analysis& m_Base;
        Analysis& m_Result;
        bool m_Taken = false, m_Moved = false;
        std::vector<SymbolReference> m_RootReferences; // the root's, erased from the base's list
        ~Hold()
        {
            if (!m_Taken)
            {
                Restore();
            }
        }
        void Restore()
        {
            if (!m_Base.m_Program || m_Base.m_Program->m_Units.empty())
            {
                return;
            }
            m_Base.m_Program->m_Units[0]->m_Source = m_Base.m_Source.get();
            m_Base.m_Program->m_Resolutions = &m_Base.m_Index;
            if (m_Moved)
            {
                // The other units' links move back with the root's own: the base stays
                // reusable, so its list must be complete again (index.references
                // invariant).
                const std::string k_Root = m_Result.m_Source->m_Path;
                m_Base.m_Index.m_References = std::move(m_Result.m_Index.m_References);
                std::erase_if(m_Base.m_Index.m_References,
                              [&](const SymbolReference& reference)
                              {
                                  return reference.m_File == k_Root;
                              });
                m_Base.m_Index.m_References.insert(m_Base.m_Index.m_References.end(),
                                                   std::make_move_iterator(m_RootReferences.begin()),
                                                   std::make_move_iterator(m_RootReferences.end()));
            }
        }
    } hold{base, result, false, false, {}};
    base.m_Reusable = false;
    const auto k_Again = [&](std::string reason)
    {
        rerun = std::move(reason);
        return Recheck::Rerun;
    };
    bool stopped = false;
    bool needsFull = false;
    auto cancelRecheck = [&]()
    {
        base.m_Reusable = true;
        return Recheck::Cancelled;
    };
    const auto k_BailAfterStep = [&]()->std::optional<enum Recheck>
    {
        if (!HasThreadBail())
        {
            return std::nullopt;
        }
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return cancelRecheck();
        }
        ClearThreadBail();
        return k_Again("stopped");
    };
    ForgetRootChecking(program);
    if (auto bailed = k_BailAfterStep())
    {
        return *bailed;
    }
    std::vector<Span> inactive;
    PrepareRoot(source, module, context.m_Plan.get(), build, inactive);
    if (auto bailed = k_BailAfterStep())
    {
        return *bailed;
    }
    InstallRoot(program, source, std::move(module), std::move(inactive));
    if (auto bailed = k_BailAfterStep())
    {
        return *bailed;
    }
    if (!RefuseStdOnly(*program.m_Units[0]))
    {
        return k_Again("stopped");
    }
    program.m_Resolutions = &result.m_Index;
    // The other units' links. A probe's base is the probe's alone (job_for), so
    // its references are moved, not copied (D272).
    if (result.m_Index.m_Probing)
    {
        hold.m_Moved = true;
        result.m_Index.m_References = std::move(base.m_Index.m_References);
        const auto k_Split =
            std::stable_partition(result.m_Index.m_References.begin(), result.m_Index.m_References.end(),
                                  [&](const SymbolReference& reference)
                                  {
                                      return reference.m_File != source.m_Path;
                                  });
        hold.m_RootReferences.assign(std::make_move_iterator(k_Split),
                                     std::make_move_iterator(result.m_Index.m_References.end()));
        result.m_Index.m_References.erase(k_Split, result.m_Index.m_References.end());
    }
    else
    {
        for (const auto& reference : base.m_Index.m_References)
        {
            if (reference.m_File != source.m_Path)
            {
                result.m_Index.m_References.push_back(reference);
            }
        }
    }
    std::optional<PollObserver> holdObserver; // test hold inside the recheck
    if (auto observer = RecheckHold(source.m_Path, result.m_Index.m_Probing))
    {
        holdObserver.emplace(std::move(observer));
    }
    RecheckRoot(program, false, needsFull);
    if (CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        return cancelRecheck();
    }
    if (HasThreadBail() || !program.m_PhasesComplete || !source.m_Diagnostics.empty())
    {
        ClearThreadBail();
        stopped = true;
    }
    else if (syntaxFailed)
    {
        stopped = true; // an incomplete file is never borrow-checked (D227)
    }
    else if (!result.m_Index.m_Probing)
    { // probes skip the borrow check (D259)
        // Match the workspace checker's phase. Borrow checking annotates
        // signatures with replacement effects which indexing does not compute.
        result.m_Bodies = DescribeBodies(*program.m_Units.front());
        uint64_t borrowWork = 0;
        if (!TryCheckBorrows(program, borrowWork, true, &result.m_Facts))
        {
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return cancelRecheck();
            }
            ClearThreadBail();
            stopped = true;
        }
        else
        {
            CheckEditorSuspensions(program);
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return cancelRecheck();
            }
            if (HasThreadBail())
            {
                ClearThreadBail();
                stopped = true;
            }
        }
    }
    if (needsFull)
    {
        return k_Again("shape"); // D242
    }
    for (size_t i = 1; i < program.m_Units.size(); ++i)
    {
        if (!program.m_Units[i]->m_Source->m_Diagnostics.empty())
        {
            return k_Again("import diagnostics");
        }
    }
    // D243: a budget the recheck hit may be one the full check would not have.
    if (std::any_of(source.m_Diagnostics.begin(), source.m_Diagnostics.end(),
                    [](const Diagnostic& diagnostic)
                    {
                        return diagnostic.m_Code == "E0002";
                    }))
    {
        return k_Again("budget");
    }
    hold.m_Taken = true;
    result.m_Program = std::move(base.m_Program);
    base.m_Program.reset();
    result.m_Inputs = base.m_Inputs;
    result.m_DependsOnEverything = false;
    result.m_Origins = std::move(base.m_Origins);
    result.m_Incremental = true;
    result.m_UnitsChecked = 1;
    return stopped ? Recheck::Stopped : Recheck::Complete;
}

auto AnalyzeOnce(const Fs::path& path, const std::string& text, int64_t version, const SourceProvider& overlays,
                 const TargetDescription& target, bool probing, Analysis* base, std::optional<size_t> focus,
                 bool trustDisk, bool testBuild, std::optional<LanguageMode> languageModeOverride, std::string& rerun)
    -> std::shared_ptr<Analysis>
{
    BuildConfig build{&target};
    build.m_TestBuild = testBuild;
    auto result = std::make_shared<Analysis>();
    result->m_Version = version;
    result->m_Target = target.m_Name;
    result->m_Index.m_Probing = probing; // a probe recheck records into this index too (D256)
    auto pathText = TryPathString(path);
    if (!pathText)
    {
        // The narrow path form can be unrepresentable (Windows code page); report,
        // never crash.
        result->m_Source = std::make_unique<Source>(Source{"<document>", text, {}});
        result->m_Source->m_Diagnostics.push_back(
            {"E9000", "cannot analyze this document path: " + pathText.error(), {0, 0}, std::nullopt});
        return result;
    }
    result->m_Source = std::make_unique<Source>(Source{std::move(*pathText), text, {}});
    auto& source = *result->m_Source;
    std::optional<PackageSpellingScope> spelling; // bound for the checker's detail strings
    bool analysisStopped = false;
    if (!source.TryValidate())
    {
        result->m_Complete = false;
        return result;
    }
    auto context = ResolveProjectContext(path);
    const LanguageMode k_LanguageMode = languageModeOverride.value_or(context.m_LanguageMode);
    result->m_LanguageMode = k_LanguageMode;
    result->m_ContextNote = std::move(context.m_Note);
    result->m_OutsideRoots = context.m_OutsideRoots;
    result->m_Project = ProjectIdentity(context);
    result->m_Navigation = std::move(context.m_Navigation);
    if (context.m_Plan)
    {
        result->m_PlanIdentity = context.m_Plan->m_Identity;
        result->m_Spellings = BuildPackageSpellings(*context.m_Plan);
    }
    spelling.emplace(result->m_Spellings);
    std::vector<Token> tokens;
    Module module;
    if (!TryLex(source, tokens) ||
        !TryParse(source, tokens, module, {.m_Layout = &result->m_Layout, .m_LanguageMode = k_LanguageMode}))
    {
        result->m_Complete = false;
        return result;
    }
    for (const auto& import : module.m_Imports)
    {
        result->m_Imports.emplace_back(import.m_Path, import.m_Span);
        result->m_ImportAliases[import.m_Alias] = import.m_Path;
    }
    // Recovered syntax errors: what parsed still loads and type-checks, so
    // hover and definition keep working while one function is mid-edit (D227).
    const bool k_SyntaxFailed = !source.m_Diagnostics.empty();
    result->m_SyntaxFailed = k_SyntaxFailed;
    // Selecting here keeps inactive ranges even when loading later stops.
    if (!TrySelectTarget(source, module, build, result->m_Inactive))
    {
        result->m_Complete = false;
        return result;
    }
    // D270: a probe recheck checks only the root body holding the cursor; a
    // full probe checks every body (it is the reference a recheck must match).
    // Tests turn the body scope off to compare a scoped recheck with an
    // unscoped one.
    static const bool k_AllBodies = TryEnvironmentValue("AGNI_INTERNAL_PROBE_ALL_BODIES").value_or(std::nullopt) == "1";
    if (base && probing && !k_AllBodies)
    {
        result->m_Index.m_ProbeFocus = focus;
    }
    const auto k_Outcome =
        base ? Recheck(*result, *base, module, context, build, overlays, k_SyntaxFailed, trustDisk, rerun)
             : Recheck::Refused;
    if (k_Outcome == Recheck::Cancelled || CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        RecordThreadCancelled();
        return nullptr;
    }
    if (k_Outcome == Recheck::Rerun)
    {
        return nullptr;
    }
    if (k_Outcome != Recheck::Refused)
    {
        result->m_Complete = k_Outcome == Recheck::Complete;
    }
    else
    {
        result->m_Index.m_ProbeFocus.reset();
        result->m_Index.m_ProbeBodiesSkipped = 0;
        result->m_Program.emplace(LoadProgramWithMode(source, std::move(module), context.m_Root, context.m_Plan.get(),
                                                      build, overlays, k_LanguageMode, false));
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return nullptr;
        }
        if (HasThreadBail())
        {
            ClearThreadBail();
            result->m_Program.reset();
            result->m_Complete = false;
            analysisStopped = true;
        }
        else
        {
            auto& program = *result->m_Program;
            result->m_DependsOnEverything = false;
            for (const auto& unit : program.m_Units)
            {
                result->m_Inputs.insert(PathKey(unit->m_Source->m_Path));
            }
            result->m_UnitsChecked = program.m_Units.size();
            result->m_Origins = UnitOrigins(program, overlays); // right after the reads
            CheckedDependencies dependencies;
            const bool k_TryReuse = rerun.empty() && !k_SyntaxFailed && source.m_Diagnostics.empty();
            if (k_TryReuse && !dependencies.Restore(program, context.m_Plan.get(), context.m_Root, result->m_Index))
            {
                if (PollCancellationNonThrowing())
                {
                    RecordThreadCancelled();
                }
                else
                {
                    ClearThreadBail();
                }
                rerun = "dependency snapshot";
                return nullptr;
            }
            result->m_DependenciesReused = dependencies.m_Reused;
            result->m_UnitsChecked -= dependencies.m_Reused;
            program.m_Resolutions = &result->m_Index;
            Check(program, false);
            if (dependencies.m_Reused && (program.m_SnapshotReclaimFailed || program.m_ReclaimFailed ||
                                          (HasThreadBail() && CurrentThreadBail() != ThreadBailKind::Cancelled)))
            {
                ClearThreadBail();
                rerun = "dependency snapshot";
                return nullptr;
            }
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                return nullptr;
            }
            if (HasThreadBail() || !program.m_PhasesComplete || !source.m_Diagnostics.empty())
            {
                ClearThreadBail();
                result->m_Complete = false;
                analysisStopped = true;
            }
            else if (k_SyntaxFailed)
            {
                result->m_Complete = false; // an incomplete file is never borrow-checked (D227)
            }
            else
            {
                if (!probing)
                { // probes skip the borrow check (D259)
                    result->m_Bodies = DescribeBodies(*program.m_Units.front());
                    uint64_t borrowWork = 0; // the editor reports no timings
                    if (!TryCheckBorrows(program, borrowWork, false, &result->m_Facts))
                    {
                        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
                        {
                            return nullptr;
                        }
                        ClearThreadBail();
                        result->m_Complete = false;
                        analysisStopped = true;
                    }
                    else
                    {
                        CheckEditorSuspensions(program);
                        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
                        {
                            return nullptr;
                        }
                        if (HasThreadBail())
                        {
                            ClearThreadBail();
                            result->m_Complete = false;
                            analysisStopped = true;
                        }
                    }
                }
                if (!analysisStopped)
                {
                    result->m_Complete = true;
                    if (!probing && k_TryReuse && source.m_Diagnostics.empty())
                    {
                        result->m_DependenciesStored = dependencies.Save(program, result->m_Index);
                    }
                }
            }
        }
    }
    // D347: the open file's doc checks (`agni check --doc-check`) as warnings,
    // once the program checked clean; W0700 (missing docs) stays a CI lint, not
    // an as-you-type one.
    if (!analysisStopped && !probing && result->m_Complete && source.m_Diagnostics.empty() && result->m_Program)
    {
        // D-C219: lints of the open file (W0920 counting `for`, with a quick
        // fix).
        auto lints =
            TryLintWithPolicy(*result->m_Program, &source, false, context.m_Plan.get(), Project::k_GeneratedSourceTree);
        if (!lints)
        {
            result->m_Complete = false;
            source.m_Diagnostics.push_back(
                {"E0005", "lint policy unavailable, results incomplete: " + lints.error(), {0, 0}, std::nullopt});
        }
        else
        {
            for (auto& d : *lints)
            {
                source.m_Warnings.push_back(std::move(d));
            }
        }
        for (auto& d : Doc::CheckDocs(*result->m_Program, {}, &source))
        {
            if (d.m_Code != "W0700")
            {
                source.m_Warnings.push_back(std::move(d));
            }
        }
    }
    if (!probing && result->m_Program && !result->m_Program->m_Units.empty() && result->m_Program->m_Structures)
    {
        IndexDeclarations(*result->m_Program, 0, result->m_Index);
    }
    // D241: a base needs every phase run over every unit (root errors allowed:
    // checking went on past them) and its imports' origins. A probe's serves only
    // the next probe (D256).
    result->m_Reusable = result->m_Program && !result->m_Program->m_Units.empty() &&
                         result->m_Program->m_PhasesComplete &&
                         result->m_Origins.size() + 1 == result->m_Program->m_Units.size();
    return result;
}
} // namespace

void StallForTests(const Fs::path& path, bool probing)
{
    if (const auto k_Spec = ReadStallSpec(path, probing); k_Spec && k_Spec->m_Poll == 0)
    {
        HoldFor(k_Spec->m_Millis);
    }
}

// The hold inside a recheck: installs the poll observer that holds once (see
// above).
auto RecheckHold(const Fs::path& path, bool probing) -> std::function<void()>
{
    static std::atomic<bool> used{false};
    static std::atomic<bool> probeUsed{false};
    const auto k_Spec = ReadStallSpec(path, probing);
    if (!k_Spec || k_Spec->m_Poll == 0 || (probing ? probeUsed : used).exchange(true))
    {
        return nullptr;
    }
    return [millis = k_Spec->m_Millis, at = k_Spec->m_Poll, seen = 0L]() mutable
    {
        if (++seen == at)
        {
            HoldsBegunCounter().fetch_add(1, std::memory_order_relaxed);
            HoldFor(millis);
        }
    };
}

auto AnalysisHolds() -> int64_t
{
    return HoldsBegunCounter().load(std::memory_order_relaxed);
}

auto OverlayKeys(const Overlays& overlays) -> std::vector<std::string>
{
    std::vector<std::string> keys;
    keys.reserve(overlays.m_Texts.size());
    for (const auto& [k_Key, k_Text] : overlays.m_Texts)
    {
        (void)k_Text;
        keys.push_back(k_Key);
    }
    return keys;
}

// What the loader reads from a project context besides the files (D241): the
// module root and every plan field. Length-prefixed, so no two contexts
// serialize alike.
auto ProjectIdentity(const ProjectContext& context) -> std::string
{
    std::string out;
    const auto k_Add = [&](const std::string& field)
    {
        out += std::to_string(field.size());
        out += ':';
        out += field;
    };
    k_Add(PathBytes(context.m_Root));
    k_Add(std::string(LanguageModeName(context.m_LanguageMode)));
    if (const auto* plan = context.m_Plan.get())
    {
        k_Add(plan->m_EntryPackage);
        k_Add(plan->m_Identity);
        for (const auto& [k_Id, k_Package] : plan->m_Packages)
        {
            k_Add(k_Id);
            k_Add(PathBytes(k_Package.m_Root));
            k_Add(PathBytes(k_Package.m_SourceRoot));
            k_Add(PathBytes(k_Package.m_Entry));
            k_Add(k_Package.m_Name);
            k_Add(k_Package.m_Version);
            k_Add(k_Package.m_Label);
            for (const auto& [k_Name, k_Dependency] : k_Package.m_Dependencies)
            {
                k_Add(k_Name);
                k_Add(k_Dependency);
            }
            k_Add("");
        }
    }
    return out;
}

namespace
{
struct NoObserver final : LoadObserver
{
    void Begin(size_t) override
    {
    }
    void Advance(const std::string&) override
    {
    }
    void End() noexcept override
    {
    }
    [[nodiscard]]
    auto Timings() const noexcept -> StageMap* override
    {
        return nullptr;
    }
};

struct NoSnapshots final : SnapshotProvider
{
    NoSnapshots() : SnapshotProvider(false, false)
    {
    }
    void Start() override
    {
    }
    [[nodiscard]]
    auto CanRead(bool, const std::string&) const -> bool override
    {
        return false;
    }
    [[nodiscard]]
    auto NamesPackage(const std::string&) const -> bool override
    {
        return false;
    }
    auto Read(bool, const std::string&, const std::filesystem::path&, SnapshotDestination, std::filesystem::path*) const
        -> bool override
    {
        return false;
    }
    void EnqueueDependencies(const std::filesystem::path&, const std::string&, bool, std::set<std::filesystem::path>&,
                             std::vector<ModuleCandidate>&) const override
    {
    }
    [[nodiscard]]
    auto FindRoute(std::string_view, std::string_view) const -> const ModuleExportRoute* override
    {
        return nullptr;
    }
    [[nodiscard]]
    auto NowNs() const -> int64_t override
    {
        return 0;
    }
    [[nodiscard]]
    auto HopFresh(const ModuleExportHop&, const std::filesystem::path&, int64_t) const -> bool override
    {
        return false;
    }
    void MarkStale() override
    {
    }
    void Attach(size_t, ModuleLinks) override
    {
    }
    void Trim(size_t) override
    {
    }
    void Finish(Program&, DiscoveredRoutes&) override
    {
    }
};

auto NoLookup(const std::filesystem::path&, size_t, ModuleAstLookup&) -> bool
{
    return false;
}
auto NoDecode(const BodySkips*, const std::filesystem::path&, const ModuleAstLookup&, const Source&, Module&) -> bool
{
    return false;
}
void NoStore(const std::filesystem::path&, const FileStatMeta&, const Source&, const std::vector<Span>&, const Module&)
{
}
constexpr ModuleReuse k_NoReuse{NoLookup, NoDecode, NoStore};

// A module load asks for the same import candidates many times (including
// missing ones). Overlay lookup canonicalizes the path on disk. Remember both
// hits and misses only for this synchronous discovery and its frozen provider.
class DiscoveryOverlays final : public SourceProvider
{
    const SourceProvider& m_Base;
    mutable std::unordered_map<Fs::path::string_type, const std::string*> m_Texts;
    // Bound both node count and copied path storage. Over-budget candidates
    // still use the ordinary lookup, without evicting the common imports.
    mutable size_t m_RemainingBytes = size_t{4} * 1024 * 1024;

public:
    explicit DiscoveryOverlays(const SourceProvider& base) : m_Base(base)
    {
    }
    [[nodiscard]]
    auto Text(const Fs::path& path) const -> const std::string* override
    {
        const auto& key = path.native();
        if (const auto k_At = m_Texts.find(key); k_At != m_Texts.end())
        {
            return k_At->second;
        }
        const auto* text = m_Base.Text(path);
        const size_t k_Bytes = key.size() * sizeof(Fs::path::value_type);
        if (m_Texts.size() < 16384 && k_Bytes <= m_RemainingBytes)
        {
            m_Texts.emplace(key, text);
            m_RemainingBytes -= k_Bytes;
        }
        return text;
    }
};
} // namespace

auto LoadProgramWithMode(Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* sourcePlan,
                         const BuildConfig& build, const SourceProvider& sources, LanguageMode languageMode,
                         bool keepPartial) -> Program
{
    const DiscoveryOverlays k_Overlays(sources);
    NoObserver observer;
    NoSnapshots snapshots;
    return DiscoverModules(entry, std::move(module), root, sourcePlan, build, k_NoReuse, observer, snapshots,
                           {.m_Sources = &k_Overlays, .m_KeepPartial = keepPartial, .m_LanguageMode = languageMode});
}

auto Analyze(const Fs::path& path, const std::string& text, int64_t version, const SourceProvider& overlays,
             const TargetDescription& target, bool probing, const std::shared_ptr<Analysis>& base,
             std::optional<size_t> focus, bool trustDisk, bool testBuild,
             std::optional<LanguageMode> languageModeOverride) -> std::shared_ptr<Analysis>
{
    ClearThreadBail();
    if (PollCancellationNonThrowing())
    { // superseded before it started
        RecordThreadCancelled();
        return nullptr;
    }
    StallForTests(path, probing);
    if (CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        return nullptr;
    }
    std::string rerun;
    auto result = AnalyzeOnce(path, text, version, overlays, target, probing, base.get(), focus, trustDisk, testBuild,
                              languageModeOverride, rerun);
    if (CurrentThreadBail() == ThreadBailKind::Cancelled)
    {
        return nullptr;
    }
    if (!result)
    {
        result = AnalyzeOnce(path, text, version, overlays, target, probing, nullptr, focus, false, testBuild,
                             languageModeOverride, rerun);
        if (CurrentThreadBail() == ThreadBailKind::Cancelled)
        {
            return nullptr;
        }
        if (result)
        {
            result->m_Fallback = rerun;
        }
    }
    if (result)
    {
        result->m_InternedTypeNameBytes = InternedTypeNameBytes();
    }
    return result;
}

} // namespace Agni::Lsp
