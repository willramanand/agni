// No-op build check (fast-builds P1c 15, D42 / D64-D70): the one implementation of the
// input-manifest hit check shared by the compiler and the project driver. A project cache hit
// avoids a compiler request (D70). The check does not depend on LLVM.
#pragma once

#include "base/Digest.hpp"
#include "cache/Products.hpp"
#include "cache/snapshot/SnapshotTelemetry.hpp"
#include "cache/StatIndex.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "partition/SpecializationStats.hpp"
#include "base/Hash.hpp"
#include "source/PackagePlan.hpp"
#include "platform/Files.hpp"
#include "source/SourceLimits.hpp"
#include "support/StageTimer.hpp"
#include "Target.hpp"
#include "WorkCounts.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Agni
{
// Work counters for scripts/perf_gate.py. The gate fixes the host platform and bypasses
// the age-sensitive stat index for reproducible object read counts.
struct Counters
{
    uint64_t m_FunctionsLowered = 0; // `define`s in the emitted module (helpers included)
    uint64_t m_IrInstructions = 0;   // instruction lines inside those definitions
    uint64_t m_CgusBuilt = 0;        // codegen units lowered + compiled this build
    uint64_t m_CgusReused = 0;       // codegen units taken from the cache
    uint64_t m_ProcessesSpawned = 0; // child processes started (not the program `run` executes)
    // Bytes of compiler-determined content fingerprinted: module sources, interfaces and (under
    // --emit-llvm) IR.
    // Native artifacts (object, executable, runtime: host toolchain + SDK) and key strings
    // (paths, environment) are hashed too but vary per host / directory, so are not counted.
    uint64_t m_BytesHashed = 0;
    // Borrow-check work units (borrow/work.h `charge`), summed over all checked function bodies.
    uint64_t m_BorrowWork = 0;
    // R4c c4 (D117): distinct generic fn instances monomorphized (timings 0.2, additive).
    uint64_t m_Instances = 0;
    uint64_t m_ModulesChecked = 0;
    // CGU artifact validation only. An input-manifest hit never looks up any objects.
    uint64_t m_ObjectBytesReused = 0;   // accepted payloads, including global std hits
    uint64_t m_ObjectDigestHits = 0;    // lookups answered by the stat index
    uint64_t m_ObjectBytesStreamed = 0; // payloads read for hashing, including rejected candidates
    // Objects, embedded runtime and helpers. Excludes host archives of vendored C.
    uint64_t m_LinkInputBytes = 0;
    // P2 b4: units whose plain bodies a module summary skipped (check + borrow check).
    uint64_t m_UnitsSummarized = 0;
    // Distinct units and plain functions that blocked summary collection through effects.
    uint64_t m_UnitsTainted = 0;
    uint64_t m_FnsTainted = 0;
    // P2 b4 slice 2: plain bodies never lexed or parsed (lazy, their unit skipped).
    uint64_t m_BodiesUnparsed = 0;
    // P2 b7: instance definitions the partition placed across all CGUs (= instances when each
    // has one owner CGU; more with AGNI_INTERNAL_INSTANCES=copies, one per using CGU).
    uint64_t m_InstancesPlaced = 0;
    // Phase 5A: CGUs emitted via the fast non-LLVM x86_64 backend vs LLVM this build.
    uint64_t m_FastCgus = 0;
    uint64_t m_LlvmCgus = 0;
    // Phase 8A: 1 when precompiled binary `std.agnimod` hydrated `shipped_std` units this build.
    uint64_t m_StdSnapshotHit = 0;
    uint64_t m_DaemonProgramHit = 0;
    // L4.3 Part 2 / L4.4 Part 2 / L-OWN.8 incremental semantic counters.
    uint64_t m_InstanceVerdictHits = 0;
    uint64_t m_InstanceVerdictMisses = 0;
    uint64_t m_SplitSurfaceCutoffs = 0;
    uint64_t m_SplitSurfaceInvalidations = 0;
    uint64_t m_SummaryViewEdges = 0;
    // L4.10 parallel body checking counters.
    uint64_t m_ParallelBodyTasks = 0;
    uint64_t m_ParallelBodyWorkers = 0;
    uint64_t m_ParallelBodyFallbacks = 0;
    // L4.9 Part 2 per-package snapshot counters.
    uint64_t m_PkgSnapshotHits = 0;
    uint64_t m_PkgSnapshotMisses = 0;
    uint64_t m_PkgSnapshotHydratedModules = 0;
    BuildWork m_Work;
    void CountIr(const std::string& ir);
    [[nodiscard]]
    auto ExplainObjects() const -> std::string;
};
// Peak RSS and current resident working set sampled from OS process counters.
struct ProcessMemorySample
{
    uint64_t m_PeakRssBytes = 0;
    uint64_t m_WorkingSetBytes = 0;
};
auto SampleProcessMemory() -> ProcessMemorySample;
struct LoweringQueryTelemetry
{
    std::string m_Mode = "use";
    uint64_t m_Functions = 0;
    uint64_t m_Edges = 0;
    uint64_t m_InlineCallerQueries = 0;
    uint64_t m_ClosureSpecQueries = 0;
    uint64_t m_InlineAstWalksAvoided = 0;
    uint64_t m_ClosureAstWalksAvoided = 0;
    uint64_t m_FallbackQueries = 0;
    double m_BuildMs = 0.0;
};
struct CrossUnitCostTelemetry
{
    bool m_Active = false;
    uint64_t m_Evaluated = 0;
    uint64_t m_Agreed = 0;
    uint64_t m_ByteOnlyAccepts = 0;
    uint64_t m_StructuralOnlyAccepts = 0;
    uint64_t m_CombinedAccepts = 0;
    uint64_t m_AvgScore = 0;
    double m_ComputeMs = 0.0;
};
// The --timings report (schema 0.2): stages, counters, cache hit, LLVM mapped. P2 a0
// (additive): `total_ms` = origin to report, `untimed_ms` = total minus the top-level stages.
struct Timings
{
    static constexpr size_t k_MaxReasonCategories = 64;
    StageMap m_Stages;
    Counters m_Counters;
    std::string m_SummaryJson; // per-origin histograms when the summary pass ran
    std::map<std::string, std::map<std::string, uint64_t, std::less<>>, std::less<>> m_Reasons;
    std::map<std::string, uint64_t, std::less<>> m_Retries;
    StageMap m_AttemptBaseline;
    StageMap m_AttemptedStages;
    StageMap m_AttemptedStagesLocal;
    uint64_t m_RetryCount = 0;
    uint64_t m_CheckProbeAttempts = 0;
    uint64_t m_CheckExactHits = 0;
    uint64_t m_CheckInputBytesRead = 0;
    uint64_t m_CheckDiagnosticsReplayed = 0;
    uint64_t m_CheckValidationUs = 0;
    // P03: function-level reuse telemetry (emitted only inside DetailJson).
    std::string m_FnReuseMode = "off";
    uint64_t m_FnReuseEligible = 0;
    uint64_t m_FnReusePredictedHits = 0;
    uint64_t m_FnReuseAdoptedHits = 0;
    uint64_t m_FnReuseBodyChanged = 0;
    uint64_t m_FnReuseDepInvalidated = 0;
    uint64_t m_FnReuseSccInvalidated = 0;
    uint64_t m_FnReuseExcluded = 0;
    uint64_t m_FnReuseMaterialized = 0;
    // I02: opt-in build function/object reuse telemetry (emitted only inside DetailJson).
    std::string m_BuildFnReuseMode = "off";
    uint64_t m_BuildFnReusePredictedSkips = 0;
    uint64_t m_BuildFnReuseAdoptedSkips = 0;
    uint64_t m_BuildFnReuseObjectValidUnits = 0;
    uint64_t m_BuildFnReuseObjectValidCgus = 0;
    uint64_t m_BuildFnReuseDirtyUnits = 0;
    uint64_t m_BuildFnReuseMissingObjectUnits = 0;
    uint64_t m_BuildFnReuseObserveActualHits = 0;
    uint64_t m_BuildFnReuseObserveOverpredicted = 0;
    uint64_t m_BuildFnReuseObserveUnderpredicted = 0;
    // P05: generic specialization telemetry (emitted only inside DetailJson).
    SpecializationStats m_Generics;
    // P06: dependency snapshot telemetry (emitted only inside DetailJson).
    SnapshotTelemetry m_Snapshots;
    // P07: lowering query index and cross-unit cost shadow telemetry (emitted only inside DetailJson).
    LoweringQueryTelemetry m_LoweringQueries;
    CrossUnitCostTelemetry m_CrossUnitCost;
    bool m_Hit = false;
    // Where `total_ms` starts: construction, or the project driver's start (adopt_driver_origin).
    std::chrono::steady_clock::time_point m_Origin = std::chrono::steady_clock::now();
    // Project compiler request: AGNI_INTERNAL_TIMINGS_ORIGIN=<steady ns>:<driver ms> (set
    // by the driver with --timings only) moves `origin` to the driver's start and records the
    // driver's work before the spawn as stage `driver`; the spawn itself lands in untimed_ms.
    void AdoptDriverOrigin();
    // The value the driver puts in AGNI_INTERNAL_TIMINGS_ORIGIN for a build started at `start`.
    static auto DriverOrigin(std::chrono::steady_clock::time_point start) -> std::string;
    // Nested stages include `<parent>.<part>`, the per-CGU codegen parts and summary_write
    // inside metadata. Everything else is top-level and counts against untimed_ms.
    static auto NestedStage(const std::string& name) -> bool;
    // A stage measured more than once (llvm_ir / object_generation once per CGU) sums its runs.
    template <class F>
    auto Measure(const std::string& name, F action)
    {
        struct Scope
        {
            Timings& m_Timings;
            const std::string& m_Name;
            std::chrono::steady_clock::time_point m_Before;
            Scope(Timings& timings, const std::string& stageName)
                : m_Timings(timings), m_Name(stageName), m_Before(std::chrono::steady_clock::now())
            {
            }
            Scope(const Scope&) = delete;
            auto operator=(const Scope&) -> Scope& = delete;
            ~Scope()
            {
                m_Timings.m_Stages[m_Name] +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - m_Before).count();
            }
        };
        const Scope k_Scope(*this, name);
        return action();
    }
    // Records one occurrence of a stable static reason category inside a bounded histogram bucket.
    // Never pass file paths, secrets, source text, or environment values.
    void RecordReason(std::string_view bucket, std::string_view category);
    // Marks the start of an attempt so subsequent Retry snapshots isolate attempted vs adopted stages.
    void BeginAttempt();
    // Snapshots current-attempt stage work into attempted stages and increments retry reason counts.
    void RecordRetry(std::string_view reason);
    // Snapshots all remaining un-attempted work in this session before a whole-session retry.
    void RecordSessionRetry(std::string_view reason);
    // Transfers retry state across a fresh FileSession created by RunWithSummaryRetry.
    void SaveRetryState() const;
    void RestoreRetryState();
    static void ClearRetryState();
    [[nodiscard]]
    auto Json(bool llvmLoaded) const -> std::string;
    [[nodiscard]]
    auto DetailJson(bool llvmLoaded) const -> std::string;
    [[nodiscard]]
    auto WriteCompanionDetail(const std::filesystem::path& timingsPath, bool llvmLoaded) const
        -> std::expected<void, std::string>;
};
// The build environment Agni would compile with, read without running it: the configured LLVM
// library and linker (path, size / mtime), the toolchain environment variables, and the compiler
// executable itself (build ID, resolved path, size and modification time).
// AGNI_INTERNAL_MISSING_TOOL=llvm|linker (test-only) reports that tool missing.
struct NoopToolchain
{
    std::string m_Llvm;        // LLVM version, library path, size, mtime (D19 / D41)
    std::string m_Environment; // fingerprint of the toolchain environment variables
    std::string m_Linker;      // linker path + mtime; empty when missing
    std::string m_Compiler;    // Agni executable path, size, mtime; empty when unreadable
    std::string m_BuildId;     // compiler's own ID or the driver's verified matching ID
    bool m_LlvmMissing = false, m_LinkerMissing = false;
    // The toolchain part of the input-manifest context (D66 / D71).
    [[nodiscard]]
    auto Identity() const -> std::string;
};
auto MakeNoopToolchain(const std::filesystem::path& compiler, std::string_view buildId) -> NoopToolchain;

// P2 a6 (D-P2.35): an optimization level (0 / 1 / 2 / 3) as cache slots, CGU keys, input manifests
// and the link identity spell it: "-O0" / "-O1" / "-O2" / "-O3". At level 1 the A/B hook
// AGNI_INTERNAL_O1_PIPELINE (backend/llvm/optimization.cc) is appended, so a measured recipe never reuses
// another recipe's objects or executable.
auto OptOption(int level) -> std::string;

// Canonical length-delimited tagged key encoder: "<tagLen>:<tag>=<valLen>:<val>\n".
void AppendTaggedKeyField(std::string& out, std::string_view tag, std::string_view value);
// True for execution-runner environment keys (strictly excluded from codegen/link identity).
auto IsRunnerEnvKey(std::string_view key) noexcept -> bool;
// Effective runtime variant name for cache/link keys (`O0`, `O0_TRACE`, `O2`, `O2_TRACE`, `ASAN`, `TSAN`, ...).
auto ResolveRuntimeVariantKey(std::string_view option, bool trace, std::string_view sanitize) -> std::string;
// Resolves effective CPU and sorted feature closure for `target` (never empty for known targets).
auto ResolveEffectiveCpuAndFeatures(const TargetDescription& target, std::string_view cpu,
                                    const std::vector<std::string>& featureChanges,
                                    std::string_view sanitizeFallback = {}) -> std::pair<std::string, std::string>;
// Lightweight SDK cache stamp (reads target-sdk.json + stat of declared used files only;
// NEVER recursively walks the sysroot on warm hits).
struct TargetSdkCacheStamp
{
    std::string m_SdkRoot;
    std::string m_Generation;
    std::string m_UsedFilesStamp;
    std::string m_RuntimeAbi;
    bool m_Available = false;
};
auto ReadTargetSdkCacheStamp(const TargetDescription& target, std::string_view explicitSdkPath,
                             StatIndex* statIndex = nullptr) -> TargetSdkCacheStamp;
// The per-output cache slot (agni-cache-6) under the cache root; `option` = opt_option(level).
auto CacheSlot(const std::string& sourcePath, const std::filesystem::path& destination, const std::string& option,
               bool trace, const std::string& sanitize = {}, const std::string& lto = {}) -> std::filesystem::path;
// Refuses a cache root / slot reached through a link (see main.cpp history: staging is emptied
// with remove_all and artifacts are renamed into the slot).
auto TryCheckCacheLinks(const std::filesystem::path& cacheRoot, const std::filesystem::path& slot)
    -> std::expected<void, std::string>;

// Compiler options shared by standalone and project builds.
// Phase 5A: codegen backend from AGNI_BACKEND, else `auto`.
auto BackendFromEnvironment() -> std::string;
// Phase 8B: `--dev-shared-deps` default from AGNI_DEV_SHARED_DEPS (default
// false / opt-in).
auto DevSharedDepsFromEnvironment() -> bool;
// Whether the toolchain captured a `-shared` link line at configure time.
auto SharedLinkConfigured() -> bool;
// The compiler and project driver share this eligibility check so `NoopRequest::dev_shared_deps`
// and link execution never diverge.
auto ResolveDevSharedDeps(std::optional<bool> cliFlag, int optLevel, std::string_view libraryKind,
                          std::string_view sanitize, bool noIncremental, bool verifyIncremental,
                          const TargetDescription& target) -> bool;

// Authenticated `<slot>/dev-deps-sidecar` metadata (MAC-protected with `LoadOrCreateCacheSecret()`).
struct DevDepsSidecarEntry
{
    std::string m_Filename;
    FileDigest m_Digest{};
};
struct DevDepsSidecar
{
    bool m_HasRuntime = false;
    std::string m_Filename;
    FileDigest m_Digest{};
    std::vector<DevDepsSidecarEntry> m_ExtraEntries;
};
auto FormatDevDepsSidecar(const Digest& secret, std::string_view filename, const FileDigest& digest) -> std::string;
auto FormatDevDepsSidecar(const Digest& secret, const std::vector<DevDepsSidecarEntry>& entries) -> std::string;
auto FormatDevDepsSidecarNone(const Digest& secret) -> std::string;
auto ParseDevDepsSidecar(const Digest& secret, std::string_view bytes) -> std::optional<DevDepsSidecar>;
// Resolves the canonical backend cache key (`fast` vs `llvm`) for a build configuration.
auto ResolveBackendKey(std::string_view backend, const std::string& option, std::string_view debug, bool sanitized,
                       std::string_view library, const TargetDescription& target, bool emitLlvm = false) -> std::string;
struct NoopRequest
{
    const SourcePlan* m_SourcePlan = nullptr; // the plan as Agni resolves it
    const TargetDescription* m_Target = nullptr;
    size_t m_Jobs = 0; // 0 = default_workers
    // --borrow-work-scale (D53): a cached build must not skip the refusal a smaller scale gives.
    size_t m_BorrowWorkScale = k_DefaultBorrowWorkScale;
    // VG G3a/G3b (PK.2): compiled host C/C++ archives and C++ runtime flag.
    std::vector<std::string> m_LinkArchives;
    std::vector<std::string> m_SharedDepPackages;
    std::vector<std::string> m_TargetFeatures;
    std::vector<std::string> m_SearchRoots;
    std::vector<std::string> m_LinkFlags;
    std::string m_SourcePath;                // absolute, lexically normal
    std::filesystem::path m_ModuleRoot;      // as resolved by Agni
    std::filesystem::path m_RequestedOutput; // absolute, lexically normal; empty = default
    std::filesystem::path m_CacheRoot;       // as passed
    std::filesystem::path m_TimingsPath;     // empty = none
    std::filesystem::path m_EmitDepsPath;    // L1.4: empty = none
    std::filesystem::path m_SourcePlanPath;  // empty = none
    // P2 a6: opt_option() of the optimization level.
    std::string m_Option = "-O0";
    // H1.3a (D76 rest): --debug level + --remap-path-prefix pairs (`from=to\n` each, in order).
    std::string m_Debug = "none";
    std::string m_Remap;
    // H1.5 (D509): sanitizer set (`address`); empty = off (context + slot unchanged).
    std::string m_Sanitize;
    // H2.4a (D581): `on` / `off` when --unsafe-checks differs from the level's default.
    std::string m_UnsafeChecks;
    // H5.3a slice 2: a plan-less build's non-default profile / feature flags
    // (build_conditions_key); empty otherwise.
    std::string m_Conditions;
    // RF2.a2: `shared` / `static` for a --lib build (keyed through `sanitize`); empty otherwise.
    // RF2.b1: its --emit-header path (absolute, lexically normal), empty = none.
    std::string m_Library;
    std::string m_Header;
    // R10.3: `thin` when ThinLTO is active; empty = off (existing manifests stay valid).
    std::string m_Lto;
    // Phase 5A: resolved backend key (`fast` vs `llvm`).
    std::string m_Backend;
    std::string m_TestFilter;
    // Cross-target canonical cache identity fields (v6). Optional; unset CPU/features resolve
    // deterministically from `m_Target` (and `m_Sanitize` fallback when legacy callers encode it).
    std::string m_Cpu;
    std::string m_RelocationModel = "pic";
    std::string m_CodeModel = "default";
    std::string m_RuntimeAbi = "1";
    std::string m_RuntimeVariant;
    std::string m_SdkRoot;
    std::string m_SdkGeneration;
    std::string m_SdkUsedFilesStamp;
    std::string m_HeaderClosureStamp;
    std::string m_AndroidNdkPath;
    std::string m_AndroidNdkStamp;
    std::string m_AndroidRuntimeStamp;
    struct NoopToolchain m_Toolchain;
    int m_AndroidApi = 0;
    bool m_Trace = false;
    bool m_LinkCpp = false;
    // Phase 8B: `--dev-shared-deps` (pre-linked cached dynamic dev dependencies).
    bool m_DevSharedDeps = false;
    bool m_Pic = true;
};
// RF2.a2 / RF2.b1: the sanitize-key part of a library build, the same in the compiler and the
// driver's in-process check: `library=<kind>`, then ` header=<path>` when a header is emitted.
auto LibraryKey(const std::string& kind, const std::string& header) -> std::string;
// The context fields hashed into InputManifest::context (D66).
auto NoopContextFields(const NoopRequest& request, StatIndex* statIndex = nullptr) -> std::vector<std::string>;
// Non-throwing variant of NoopContextFields; returns nullopt if context paths cannot be resolved.
auto TryNoopContextFields(const NoopRequest& request, StatIndex* statIndex = nullptr)
    -> std::optional<std::vector<std::string>>;
// The request's input manifest file (D65).
auto NoopManifestFile(const NoopRequest& request) -> std::filesystem::path;
// H1.3a: a Windows debug build's executable names `<output>.pdb` beside it; with that file gone
// the executable is not current (relink). Existence only: the PDB digest joins the executable
// record later (debt). Off / ELF (DWARF inside the executable): never missing.
auto DebugPdbMissing(const TargetDescription& target, const std::string& debug, const std::filesystem::path& output)
    -> bool;
// RF2.a2: debug_pdb_missing for an executable (`library` empty) or a DLL, which on Windows is
// also not current without its import library `<output>.lib`; a static archive has neither
// (its objects carry the debug info), so never misses one. A library's emitted `header` (RF2.b1)
// must exist too (existence only: an edited header is not rewritten by a no-op, debt).
auto LibraryProductsMissing(const TargetDescription& target, const std::string& library, const std::string& header,
                            const std::string& debug, const std::filesystem::path& output) -> bool;
// H1.5 (D510): a Windows ASan build's executable loads the ASan DLL from its own directory; with
// that copy gone or of another size than the configured one, the executable is not current.
auto SanitizerRuntimeMissing(const TargetDescription& target, const std::string& sanitize,
                             const std::filesystem::path& output) -> bool;
// HX1.7 (L312): whether the sanitize key's own set (its first part) holds `address`; library
// names, fuzz targets and other key parts never count.
auto SanitizeKeyHasAddress(std::string_view sanitize) -> bool;
// H1.5 (D508): a `--sanitize=` set spelling as Agni takes it, normalized (`fuzzer,address` ->
// `address,fuzzer`); nullopt = not a set name. Which sets build is per target (below).
auto SanitizerSet(std::string_view spelling) -> std::optional<std::string>;
// The canonical set names sanitizer_set accepts (`fuzzer,address` is an alias of the third).
auto SanitizerNames() -> const std::vector<std::string_view>&;
// sanitizer_names() as "a, b, c or d" (`none` first when `with_none`; `quote` wraps each in "").
// Every bad-spelling message (E0005, PKG0001) is built from it.
auto SanitizerChoices(bool withNone, bool quote) -> std::string;
// H1.5 slice 5c: the sets this compiler builds for `target` (capabilities `sanitizers`; any other
// parsed set is E0816): `address` where the ASan link line was captured (Windows also needs the
// DLL, D510; Linux links the static runtime, D512).
auto BuildableSanitizers(const TargetDescription& target) -> std::vector<std::string>;
// The capabilities `sanitizers` value: a JSON array of buildable_sanitizers(target).
auto SanitizersJson(const TargetDescription& target) -> std::string;
// P2 b8 kill switch (history.md#toolchain "Incremental builds"): AGNI_NO_INCREMENTAL set to
// anything but
// "" or "0" makes every build clean-equivalent, like `--no-incremental`: no input-manifest no-op,
// no module-summary or CGU-manifest reads (records are still written, as a clean build would).
auto IncrementalDisabledByEnvironment() -> bool;
// Fault-injection environments, the kill switch and a missing LLVM / linker disable the fast
// path (D68).
auto NoopAllowed(const NoopRequest& request) -> bool;

struct NoopHit
{
    std::filesystem::path m_Output;
    uint64_t m_Cgus = 0;
    std::vector<std::string> m_DepInputs;
};

// L1.4: formats a Makefile / Ninja `.d` depfile (`target: \\\n  dep1 ...`) escaping spaces,
// tabs, `#`, `$`, and non-drive `:` in the target, deduplicating `deps` in first-seen order.
auto FormatDepfile(std::string_view target, const std::vector<std::string>& deps) -> std::string;
// The hit check, measured as stage `input_manifest`: context, recorded sources (size + keyed
// digest), replayed probes, then the executable and CGU manifest under the output lock. Any
// difference or exception is a miss (nullopt). `secret` and `entry_read` keep what was read for
// the slow path. On a hit `timings` holds the hit's counters, `hit` and stage.
auto CheckNoop(const NoopRequest& request, Timings& timings, std::optional<Digest>& secret,
               std::optional<BoundedRead>& entryRead, std::string* explain = nullptr) -> std::optional<NoopHit>;
// What Agni prints for a hit (stdout, stderr): the build report and, in human mode, "Built".
auto NoopHitReport(const NoopRequest& request, bool json, const std::string& target,
                   const std::filesystem::path& output, DiagnosticVersion version)
    -> std::pair<std::string, std::string>;
} // namespace Agni
