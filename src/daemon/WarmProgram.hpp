#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/StringHash.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/BodySummaries.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "partition/Reachability.hpp"
#include "source/InputProbe.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

// --- 4. In-memory Warm Checked Program Cache (Root & Any-Module Body Recheck
// Fast Path) ---

struct WarmUnitStamp
{
    std::string m_CanonicalPath;
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    Digest m_CompiledRawDigest{};
    std::vector<std::tuple<std::string, FileStatMeta, Digest>> m_EmbeddedStats;
};

struct DirtyNonRootUnit
{
    size_t m_UnitIndex = 0;
    FileStatMeta m_Stat{};
    std::string m_SourceText;
    Digest m_RawDigest{};
};

struct WarmProgramDiff
{
    bool m_Usable = false; // false => full miss (embed/shipped_std/probe/deleted/too-large)
    bool m_RootDirty = false;
    std::vector<DirtyNonRootUnit> m_DirtyNonRoot; // sorted by unit_index ascending
    // Clean non-root units whose mtime/ctime drifted with identical bytes (or
    // exited racy window):
    // `(unit_index, refreshed_stat, stored_at_ns_before_read)` so warm cache can
    // refresh stamp.
    std::vector<std::tuple<size_t, FileStatMeta, int64_t>> m_RefreshedStamps;
};

struct WarmProgramEntry
{
    std::string m_ContextKey;
    uint64_t m_Generation = 0;
    std::unique_ptr<Source> m_RootSource;
    bool m_RootStubbed = false; // true after root error scrub: forces root_dirty
                                // = true on next hit
    std::unique_ptr<Program> m_Program;
    std::vector<WarmUnitStamp> m_NonRootStamps; // for units[1..N-1]
    std::vector<InputProbe> m_UniqueProbes;     // deduplicated from program->inputs_log
    std::vector<uint8_t> m_UnitHadSkippedBodies;
    // Invariant per-unit hashes for units[0..N-1] (keyed by `secret`).
    Digest m_Secret{};
    std::vector<std::string> m_UnitInputs;
    std::vector<std::string> m_SourceFingerprints;
    std::vector<std::pair<std::string, size_t>> m_InterfaceFingerprints;
    std::vector<Digest> m_SourceDigests;
    std::vector<std::string> m_InterfaceSurfaceHashes;
    StringUnorderedMap<std::vector<size_t>> m_UnitsByModule;
    std::optional<SummaryReachMap> m_CachedSummaryReach;
    // Minimal BodySummaries holding `predict` digests for units with
    // `f.summary_skipped`, so reachability/instances can look up skipped bodies
    // in `cached_summary_reach` on warm hits.
    std::unique_ptr<BodySummaries> m_CachedBodySummaries;
    // Per-unit warnings captured during the check so warm hits emit identical
    // warnings in unit order.
    std::vector<std::vector<Diagnostic>> m_UnitWarnings;
    std::vector<Diagnostic> m_ExtraNonRootWarnings;
};

// Takes ownership of a cached warm Program matching `context_key` (if present).
auto DaemonTakeWarmProgram(const std::string& contextKey) -> std::unique_ptr<WarmProgramEntry>;

// Captures & verifies a single unit's file stamp (and embedded file stamps)
// against its compiled bytes to reject mid-build edits before storing into
// WarmProgramCache.
auto DaemonCaptureSingleWarmStamp(const Unit& u, size_t sourceLimit, WarmUnitStamp& stamp) -> bool;

// Captures & verifies non-root file stamps against the exact compiled Program
// bytes to reject mid-build edits before storing into WarmProgramCache.
auto DaemonCaptureWarmNonRootStamps(const Program& program, size_t sourceLimit, std::vector<WarmUnitStamp>& out)
    -> bool;

// Phase 7A: Validates all embedded files, shipped_std units, and filesystem
// probes, and classifies unit 0 (`root_dirty`) and every user non-root unit
// (`dirty_non_root`) as clean or dirty (respecting the 2s racily-clean guard
// with content byte verification fallback).
auto DaemonDiffWarmProgram(const WarmProgramEntry& entry, const Source& rootSource, size_t sourceLimit, size_t workers,
                           WarmProgramDiff& diff) -> bool;

// Validates that all non-root files, embedded files, and deduplicated
// filesystem probes still match the disk with zero dirty non-root units (legacy
// wrapper over `DaemonDiffWarmProgram`).
auto DaemonValidateWarmProgram(const WarmProgramEntry& entry, size_t sourceLimit, size_t workers) -> bool;

// Stores (or returns) a clean WarmProgramEntry into the bounded LRU cache.
void DaemonStoreWarmProgram(std::unique_ptr<WarmProgramEntry> entry);

void DaemonReleaseWarmPin(uint64_t bytes) noexcept;

class WarmPinGuard
{
public:
    WarmPinGuard() = default;
    explicit WarmPinGuard(uint64_t pinnedBytes) noexcept : m_PinnedBytes(pinnedBytes)
    {
    }
    ~WarmPinGuard()
    {
        Release();
    }
    WarmPinGuard(const WarmPinGuard&) = delete;
    auto operator=(const WarmPinGuard&) -> WarmPinGuard& = delete;
    WarmPinGuard(WarmPinGuard&& other) noexcept : m_PinnedBytes(other.m_PinnedBytes)
    {
        other.m_PinnedBytes = 0;
    }
    auto operator=(WarmPinGuard&& other) noexcept -> WarmPinGuard&
    {
        if (this != &other)
        {
            Release();
            m_PinnedBytes = other.m_PinnedBytes;
            other.m_PinnedBytes = 0;
        }
        return *this;
    }
    void Release() noexcept
    {
        if (m_PinnedBytes > 0)
        {
            const uint64_t k_Bytes = m_PinnedBytes;
            m_PinnedBytes = 0;
            DaemonReleaseWarmPin(k_Bytes);
        }
    }
    [[nodiscard]]
    auto PinnedBytes() const noexcept -> uint64_t
    {
        return m_PinnedBytes;
    }
    [[nodiscard]]
    auto Active() const noexcept -> bool
    {
        return m_PinnedBytes > 0;
    }

private:
    uint64_t m_PinnedBytes = 0;
};

struct WarmProgramLease
{
    std::string m_ContextKey;
    uint64_t m_Generation = 0;
    std::unique_ptr<WarmProgramEntry> m_Entry;
    WarmPinGuard m_Pin;
};

auto DaemonAcquireWarmProgram(const std::string& contextKey) -> WarmProgramLease;
auto DaemonPublishWarmProgram(WarmProgramLease&& lease) -> bool;

} // namespace Agni
