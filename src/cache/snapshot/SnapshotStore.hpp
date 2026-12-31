#pragma once

// Phase 8A: MAC-verified binary pre-compiled stdlib snapshot (`std.agnimod`) in
// `AGNI_STD_CACHE`.
//
// Stores a self-contained, position-independent binary bundle of checked &
// borrow-checked `shipped_std` units (source text + target-selected, checked
// `Module` AST + borrow results + `Program`-level
// nominal/conformance/layout/body-check tables) under
// `<std_cache>/snapshot/<ctx_key>.agnimod`.
//
// Security & soundness invariants:
//   - Magic `"AGMD01\0\0"`, version `kStdSnapshotVersion`, keyed BLAKE3 MAC
//   verified in
//     constant time over the entire header + payload BEFORE parsing any payload
//     byte.
//   - Hard file size cap (`kStdSnapshotMaxBytes = 64 MiB`), unit cap
//   (`4096`), string cap,
//     AST recursion depth cap (`512`), and EVERY count bounded against
//     remaining bytes BEFORE any `.reserve(...)`.
//   - Every hydrated `shipped_std` file is freshness-verified against disk
//   (`FileStatMeta` outside
//     the 2s racily-clean window, or full BLAKE3 byte comparison inside the 2s
//     window). Any edit, corruption, truncation, oversize file, symlink, or
//     pointer/bounds mismatch falls back silently to normal `.agni` loading and
//     self-heals on publish.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/StringHash.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/References.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "source/ExportRoute.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Returns false when `AGNI_STD_SNAPSHOT` is
// `"off"`, `"0"`, or `"false"`; true otherwise.
auto StdSnapshotEnabled() -> bool;

// Current wall-clock timestamp in Unix nanoseconds (for 2s racily-clean
// freshness checks).
auto StdSnapshotNowNs() -> int64_t;

// Computes the full context digest keying a snapshot (binds
// `std_summary_context` + canonical `std_root` path + snapshot format version).
auto StdSnapshotContextDigest(std::string_view stdSummaryContext, const std::filesystem::path& stdRoot) -> Digest;

struct StdSnapshotUnitIndex
{
    std::string m_ModuleName;
    std::string m_RelPath; // forward-slash path relative to `std_root`
    std::string m_RuntimePath;
    Digest m_SourceBlake3{};
    FileStatMeta m_Stat{};
    int64_t m_StoredAtNs = 0;
    std::vector<std::string> m_DepModules;
    uint32_t m_SourceOffset = 0;
    uint32_t m_SourceSize = 0;
    uint32_t m_BlobOffset = 0;
    uint32_t m_BlobSize = 0;
};

struct StdSnapshotHydration
{
    bool m_AnyStaleOnDisk = false;
    // Indexed by `program.units` index (only populated for hydrated units).
    std::vector<std::optional<StdSnapshotUnitFixups>> m_UnitFixups;
    std::vector<ModuleExportRoute> m_ExportRoutes;
};

// NOLINTNEXTLINE(bugprone-exception-escape): StringUnorderedMap move allocates
// on MSVC
struct StdSnapshot
{
    Digest m_ContextDigest{};
    Digest m_ManifestDigest{};
    std::string m_RawBytes;
    std::vector<StdSnapshotUnitIndex> m_Units;
    StringUnorderedMap<size_t> m_ByRelPath;
    StringUnorderedMap<size_t> m_ByModuleName;
    std::vector<ModuleExportRoute> m_ExportRoutes;
    StringUnorderedMap<size_t> m_ByExportKey;
    uint32_t m_ProgOffset = 0;
    uint32_t m_ProgSize = 0;
    // Daemon in-memory snapshot cache: shares authenticated raw bytes &
    // pre-decoded program tables across warm requests without copying megabytes
    // or re-parsing tables.
    std::shared_ptr<const std::string> m_SharedRawBytes;
    std::shared_ptr<const void> m_DecodedProgTables;

    [[nodiscard]]
    auto RawView() const noexcept -> std::string_view
    {
        if (!m_RawBytes.empty())
        {
            return m_RawBytes;
        }
        if (m_SharedRawBytes)
        {
            return *m_SharedRawBytes;
        }
        return {};
    }

    [[nodiscard]]
    auto FindExportRoute(std::string_view fromModule, std::string_view symbolName) const -> const ModuleExportRoute*
    {
        std::string key;
        key.reserve(fromModule.size() + 1 + symbolName.size());
        key.append(fromModule);
        key.push_back('\x1f');
        key.append(symbolName);
        if (const auto k_It = m_ByExportKey.find(key); k_It != m_ByExportKey.end())
        {
            return &m_ExportRoutes[k_It->second];
        }
        return nullptr;
    }

    [[nodiscard]]
    auto FindRelPath(std::string_view rel) const -> std::optional<size_t>
    {
        if (const auto k_It = m_ByRelPath.find(rel); k_It != m_ByRelPath.end())
        {
            return k_It->second;
        }
        return std::nullopt;
    }

    [[nodiscard]]
    auto FindModule(std::string_view moduleName) const -> std::optional<size_t>
    {
        if (const auto k_It = m_ByModuleName.find(moduleName); k_It != m_ByModuleName.end())
        {
            return k_It->second;
        }
        return std::nullopt;
    }

    // Thread-safe: decodes unit `snap_idx` from the authenticated `raw_bytes`
    // buffer into `out_source`, `out_module`, `out_inactive_spans`, and
    // `out_fixups`.
    [[nodiscard]]
    auto DecodeUnit(size_t snapIdx, const std::filesystem::path& canonicalPath, Source& outSource, Module& outModule,
                    std::vector<Span>& outInactiveSpans, StdSnapshotUnitFixups& outFixups) const -> bool;
};

// Verifies magic, version, flags, size cap, keyed BLAKE3 MAC, context digest,
// manifest digest, and parses the snapshot unit index table. Returns nullopt on
// any mismatch or corruption.
auto ParseStdSnapshot(const Digest& secret, const Digest& expectedContextDigest, std::string bytes,
                      size_t maxBytes = k_StdSnapshotMaxBytes) -> std::optional<StdSnapshot>;

// Verifies that on-disk `full_path` still matches `entry` (stat match outside
// 2s racily-clean window, or full BLAKE3 verification inside the 2s window).
auto VerifyStdSnapshotFileFresh(const Digest& expectedBlake3, const FileStatMeta& expectedStat, uint32_t expectedSize,
                                int64_t storedAtNs, const std::filesystem::path& fullPath, int64_t nowNs,
                                FileStatMeta& outStat) -> bool;
auto VerifyStdSnapshotUnitFresh(const StdSnapshotUnitIndex& entry, const std::filesystem::path& fullPath, int64_t nowNs,
                                FileStatMeta& outStat) -> bool;

// Finalizes snapshot hydration after `load_program` finishes:
// - Verifies transitive hydration consistency atomically (if any stdlib unit
// fails fixup, was
//   stale on disk, or depends on an unhydrated unit, cancels hydration for
//   EVERY unit and returns 0 so the caller reloads cleanly from source without
//   partial state or budget double-counting).
// - Applies all per-unit pointer fixups and hydrates `Program`-level tables
// (structures,
//   enumerations, instances, tuples, closure envs, result shapes, layouts,
//   depths, conformances, associated types/consts, conformance methods/homes,
//   sealed_methods, const_functions, non_root_body_checks, has_const_for)
//   filtered strictly to the live hydrated unit set.
// Returns the number of hydrated `shipped_std` units (0 on fallback).
auto HydrateStdSnapshotProgram(Program& program, const StdSnapshot& snapshot) -> size_t;
// A standalone program has no package ID. Hydrate only the imported
// modules after the caller has verified their inputs and decoded them.
auto HydrateStandaloneImports(Program& program, const StdSnapshot& snapshot) -> size_t;

// G5.0: hydrate's first async step: attaches a decoded async fn's poll (moved
// into `program.async_polls`). False (hydrate falls back) for a fn that is not
// async or already has a poll (a duplicate entry), or a missing poll. Exposed
// for tests.
auto AttachStdAsyncPoll(Program& program, StdSnapshotUnitFixups::AsyncFnFixup& fixup) -> bool;

// Serializes all checked `shipped_std` units & pure-std `Program` tables from
// `program` (optionally union-merging untouched valid units from
// `existing_to_merge`) into a MAC-signed `std.agnimod` byte buffer. Returns
// nullopt if any unit is un-snapshotable or size exceeds cap.
auto SerializeStdSnapshot(const Digest& secret, const Digest& contextDigest, const Program& program,
                          const std::filesystem::path& stdRoot, const StdSnapshot* existingToMerge = nullptr)
    -> std::optional<std::string>;

} // namespace Agni
