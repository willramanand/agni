#pragma once

// Phase 8A: MAC-verified binary pre-compiled stdlib snapshot (`std.cxmod`) in `AGNI_STD_CACHE`.
//
// Stores a self-contained, position-independent binary bundle of checked & borrow-checked
// `shipped_std` units (source text + target-selected, checked `Module` AST + borrow results +
// `Program`-level nominal/conformance/layout/body-check tables) under
// `<std_cache>/snapshot/<ctx_key>.cxmod`.
//
// Security & soundness invariants:
//   - Magic `"CXMD01\0\0"`, version `std_snapshot_version`, keyed BLAKE3 MAC verified in
//     constant time over the entire header + payload BEFORE parsing any payload byte.
//   - Hard file size cap (`std_snapshot_max_bytes = 64 MiB`), unit cap (`4096`), string cap,
//     AST recursion depth cap (`512`), and EVERY count bounded against remaining bytes BEFORE
//     any `.reserve(...)`.
//   - Every hydrated `shipped_std` file is freshness-verified against disk (`FileStatMeta` outside
//     the 2s racily-clean window, or full BLAKE3 byte comparison inside the 2s window). Any edit,
//     corruption, truncation, oversize file, symlink, or pointer/bounds mismatch falls back
//     silently to normal `.agni` loading and self-heals on publish.

#include "base/digest.h"
#include "base/string_hash.h"
#include "build_cache.hpp"
#include "hash.hpp"
#include "model/ast.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "modules/body_skips.h"
#include "modules/source_plan.h"
#include "platform/file_stat.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/layout.h"
#include "syntax/token.h"
#include "target.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crux {

inline constexpr char std_snapshot_magic[8] = {'C', 'X', 'M', 'D', '0', '1', '\0', '\0'};
// 3: closure env struct refs; 4: async fn operation types + polls (G5.0)
// 5: scoped type parameters and parametric instance names (L3.4)
// 6: sealed enum annotations (LC2)
// 7: literal roles on resolved type traits (LC2)
// 8: sealed interface annotations (LC2)
// 9: inferred result-free requirements on generic function parameters
// 10: separate result-free requirements on associated types
// 11: shared-only borrow requirements on generic function parameters
// 12: inferred value requirements with their originating field locations
// 13: resolved conditional bounds and operands stored with each conformance
// 14: preserve checked whole-value moves through a generic Fn bound
// 15: TypeTraits marker/plain/zero_valid bits and per-declaration CapFormulas
// 16: Capability opt-out flags/spans and public Copy/Plain promise metadata
// 18: L5.2 bounded export index routes
// 22: retain method receiver autoref for two-phase borrowing in hydrated instances
// 23: charge result positions only to the snapshot that owns each unit
inline constexpr uint32_t std_snapshot_version = 23;
inline constexpr size_t std_snapshot_header_bytes = 48; // 8 magic + 4 ver + 4 flags + 32 MAC
inline constexpr size_t std_snapshot_max_bytes = size_t{64} << 20; // 64 MiB
inline constexpr size_t std_snapshot_max_units = 4096;
inline constexpr size_t std_snapshot_max_export_routes = 16384;
inline constexpr size_t std_snapshot_max_export_hops = 32;
inline constexpr size_t std_snapshot_max_strings = size_t{1} << 22;
inline constexpr size_t std_snapshot_max_depth = 512;

// Returns false when `AGNI_STD_SNAPSHOT` (fallback `CRUX_STD_SNAPSHOT`) is `"off"`, `"0"`,
// or `"false"`; true otherwise.
bool std_snapshot_enabled();

// Current wall-clock timestamp in Unix nanoseconds (for 2s racily-clean freshness checks).
int64_t std_snapshot_now_ns();

// Computes the full context digest keying a snapshot (binds `std_summary_context` + canonical
// `std_root` path + snapshot format version).
Digest std_snapshot_context_digest(std::string_view std_summary_context,
                                   const std::filesystem::path& std_root);

struct StdSnapshotExportHop {
    std::string module_name;
    std::string rel_path; // forward-slash path relative to `std_root`
    Digest source_blake3{};
    FileStatMeta stat{};
    uint32_t source_size = 0;
    int64_t stored_at_ns = 0;
};

struct StdSnapshotExportRoute {
    std::string from_module;
    std::string symbol_name;
    std::string target_module;
    std::string target_symbol;
    std::vector<StdSnapshotExportHop> hops;
};

struct StdSnapshotUnitIndex {
    std::string module_name;
    std::string rel_path; // forward-slash path relative to `std_root`
    std::string runtime_path;
    Digest source_blake3{};
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
    std::vector<std::string> dep_modules;
    uint32_t source_offset = 0;
    uint32_t source_size = 0;
    uint32_t blob_offset = 0;
    uint32_t blob_size = 0;
};

struct SnapUnitRef {
    std::string module_name; // empty = null
};
struct SnapIfaceRef {
    std::string module_name; // empty = null
    uint32_t iface_idx = 0;
};
struct SnapFnRef {
    std::string module_name; // empty = null
    // 0 = null, 1 = module.functions, 2 = module.synthesized_methods, 3 = the async_poll of
    // module.functions[fn_idx]
    uint8_t kind = 0;
    uint32_t fn_idx = 0;
};
struct SnapStructRef {
    std::string module_name; // empty = null
    uint32_t struct_idx = 0;
    // Non-empty = a `shipped_std` closure env template (`program.closure_environments`, not in
    // any `module.structures`) named by its type name; a generic closure's env instance
    // (`$closure0$env<R, F>`) points at one through `instance_of`.
    std::string env_name;
};
struct SnapEnumRef {
    std::string module_name; // empty = null
    uint32_t enum_idx = 0;
};
struct SnapConstRef {
    std::string module_name; // empty = null
    uint32_t const_idx = 0;
};

// Pending cross-unit pointer fixups collected while decoding one unit in isolation (parallel-safe),
// resolved in one pass after `load_program` populates `program.units`.
struct StdSnapshotUnitFixups {
    struct StructDestructorFixup {
        size_t struct_idx = 0;
        SnapFnRef fn;
    };
    struct StructGenericUnitFixup {
        size_t struct_idx = 0;
        SnapUnitRef unit;
    };
    struct StructClosureFixup {
        size_t struct_idx = 0;
        SnapFnRef fn;
    };
    struct EnumDestructorFixup {
        size_t enum_idx = 0;
        SnapFnRef fn;
    };
    struct EnumGenericUnitFixup {
        size_t enum_idx = 0;
        SnapUnitRef unit;
    };
    struct GenericParamIfaceFixup {
        GenericParam* param = nullptr;
        std::vector<SnapIfaceRef> ifaces;
    };
    struct ResultMemberFixup {
        ResultMember* member = nullptr;
        SnapFnRef target;
    };
    struct ValueRequirementFixup {
        std::shared_ptr<ValueRequirement> requirement;
        SnapUnitRef unit;
    };
    struct FnPtrFixup {
        Function* fn = nullptr;
        SnapIfaceRef bound_iface;
        SnapIfaceRef dyn_iface;
        SnapFnRef default_template;
    };
    struct ExprPtrFixup {
        Expr* expr = nullptr;
        SnapIfaceRef bound_iface;
        SnapIfaceRef dyn_iface;
        std::optional<std::pair<SnapFnRef, std::vector<Type>>> instance_call;
        std::vector<std::optional<std::pair<SnapFnRef, std::vector<Type>>>> dyn_slot_calls;
        bool has_dyn_slot_calls = false;
    };

    std::vector<StructDestructorFixup> struct_destructors;
    std::vector<StructGenericUnitFixup> struct_generic_units;
    std::vector<StructClosureFixup> struct_closures;
    std::vector<EnumDestructorFixup> enum_destructors;
    std::vector<EnumGenericUnitFixup> enum_generic_units;
    std::vector<std::string> implicit_import_modules;
    // Per-AST-node pointer fixups recorded during parallel decode. Moving `Module` into `Unit`
    // transfers heap-allocated `unique_ptr<Expr>`/`unique_ptr<Stmt>`/`unique_ptr<Function>` and
    // `std::vector` buffers without reallocating, so recorded pointers remain stable.
    std::vector<GenericParamIfaceFixup> generic_param_ifaces;
    std::vector<ResultMemberFixup> result_members;
    std::vector<ValueRequirementFixup> value_requirements;
    std::vector<FnPtrFixup> fn_ptrs;
    std::vector<ExprPtrFixup> expr_ptrs;
    // G5.0: an `async fn` / `gen fn` of the unit: its operation type (a `closure_environments`
    // entry, by name) and its decoded poll / next, moved into `Program::async_polls` on hydrate.
    struct AsyncFnFixup {
        Function* fn = nullptr;
        SnapStructRef op;
        std::unique_ptr<Function> poll;
    };
    std::vector<AsyncFnFixup> async_fns;
};

struct StdSnapshotHydration {
    bool any_stale_on_disk = false;
    // Indexed by `program.units` index (only populated for hydrated units).
    std::vector<std::optional<StdSnapshotUnitFixups>> unit_fixups;
    std::vector<StdSnapshotExportRoute> export_routes;
};

// NOLINTNEXTLINE(bugprone-exception-escape): StringUnorderedMap move allocates on MSVC
struct StdSnapshot {
    Digest context_digest{};
    Digest manifest_digest{};
    std::string raw_bytes;
    std::vector<StdSnapshotUnitIndex> units;
    StringUnorderedMap<size_t> by_rel_path;
    StringUnorderedMap<size_t> by_module_name;
    std::vector<StdSnapshotExportRoute> export_routes;
    StringUnorderedMap<size_t> by_export_key;
    uint32_t prog_offset = 0;
    uint32_t prog_size = 0;
    // Daemon in-memory snapshot cache: shares authenticated raw bytes & pre-decoded program tables
    // across warm requests without copying megabytes or re-parsing tables.
    std::shared_ptr<const std::string> shared_raw_bytes;
    std::shared_ptr<const void> decoded_prog_tables;

    [[nodiscard]] std::string_view raw_view() const noexcept {
        if (!raw_bytes.empty()) {
            return raw_bytes;
        }
        if (shared_raw_bytes) {
            return *shared_raw_bytes;
        }
        return {};
    }

    [[nodiscard]] const StdSnapshotExportRoute*
    find_export_route(std::string_view from_module, std::string_view symbol_name) const {
        std::string key;
        key.reserve(from_module.size() + 1 + symbol_name.size());
        key.append(from_module);
        key.push_back('\x1f');
        key.append(symbol_name);
        if (const auto it = by_export_key.find(key); it != by_export_key.end()) {
            return &export_routes[it->second];
        }
        return nullptr;
    }

    [[nodiscard]] std::optional<size_t> find_rel_path(std::string_view rel) const {
        if (const auto it = by_rel_path.find(rel); it != by_rel_path.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    [[nodiscard]] std::optional<size_t> find_module(std::string_view module_name) const {
        if (const auto it = by_module_name.find(module_name); it != by_module_name.end()) {
            return it->second;
        }
        return std::nullopt;
    }

    // Thread-safe: decodes unit `snap_idx` from the authenticated `raw_bytes` buffer into
    // `out_source`, `out_module`, `out_inactive_spans`, and `out_fixups`.
    [[nodiscard]] bool decode_unit(size_t snap_idx, const std::filesystem::path& canonical_path,
                                   Source& out_source, Module& out_module,
                                   std::vector<Span>& out_inactive_spans,
                                   StdSnapshotUnitFixups& out_fixups) const;
};

// Verifies magic, version, flags, size cap, keyed BLAKE3 MAC, context digest, manifest digest,
// and parses the snapshot unit index table. Returns nullopt on any mismatch or corruption.
std::optional<StdSnapshot> parse_std_snapshot(const Digest& secret,
                                              const Digest& expected_context_digest,
                                              std::string bytes,
                                              size_t max_bytes = std_snapshot_max_bytes);

// Verifies that on-disk `full_path` still matches `entry` (stat match outside 2s racily-clean
// window, or full BLAKE3 verification inside the 2s window).
bool verify_std_snapshot_file_fresh(const Digest& expected_blake3,
                                    const FileStatMeta& expected_stat, uint32_t expected_size,
                                    int64_t stored_at_ns, const std::filesystem::path& full_path,
                                    int64_t now_ns, FileStatMeta& out_stat);
bool verify_std_snapshot_unit_fresh(const StdSnapshotUnitIndex& entry,
                                    const std::filesystem::path& full_path, int64_t now_ns,
                                    FileStatMeta& out_stat);

// Finalizes snapshot hydration after `load_program` finishes:
// - Verifies transitive hydration consistency atomically (if any stdlib unit fails fixup, was
//   stale on disk, or depends on an unhydrated unit, cancels hydration for EVERY unit and returns
//   0 so the caller reloads cleanly from source without partial state or budget double-counting).
// - Applies all per-unit pointer fixups and hydrates `Program`-level tables (structures,
//   enumerations, instances, tuples, closure envs, result shapes, layouts, depths, conformances,
//   associated types/consts, conformance methods/homes, sealed_methods, const_functions,
//   non_root_body_checks, has_const_for) filtered strictly to the live hydrated unit set.
// Returns the number of hydrated `shipped_std` units (0 on fallback).
size_t hydrate_std_snapshot_program(Program& program, const StdSnapshot& snapshot);

// G5.0: hydrate's first async step: attaches a decoded async fn's poll (moved into
// `program.async_polls`). False (hydrate falls back) for a fn that is not async or already
// has a poll (a duplicate entry), or a missing poll. Exposed for tests.
bool attach_std_async_poll(Program& program, StdSnapshotUnitFixups::AsyncFnFixup& fixup);

// Serializes all checked `shipped_std` units & pure-std `Program` tables from `program`
// (optionally union-merging untouched valid units from `existing_to_merge`) into a MAC-signed
// `std.cxmod` byte buffer. Returns nullopt if any unit is un-snapshotable or size exceeds cap.
std::optional<std::string> serialize_std_snapshot(const Digest& secret,
                                                  const Digest& context_digest,
                                                  const Program& program,
                                                  const std::filesystem::path& std_root,
                                                  const StdSnapshot* existing_to_merge = nullptr);

// L4.9: Generalized per-package checked snapshots (`.cxpkgmod`).
inline constexpr char pkg_snapshot_magic[8] = {'C', 'X', 'P', 'K', '0', '1', '\0', '\0'};
// v10 binds checked package types to their standard library inputs, including
// source offsets that occur in generic type identities.
// v11 includes package-local re-export files bypassed by the loader.
inline constexpr uint32_t pkg_snapshot_version = 11;
inline constexpr size_t pkg_snapshot_max_deps = 4096;

struct PackageSourceInput {
    std::string rel_path;
    Digest source_blake3{};
    FileStatMeta stat{};
    int64_t stored_at_ns = 0;
};

// NOLINTNEXTLINE(bugprone-exception-escape): map move allocates on MSVC
struct PackageSnapshot {
    std::string package_id;
    SplitSurfaceHash package_surface{};
    std::vector<PackageSnapshotDep> upstream_deps;
    std::vector<PackageSourceInput> std_inputs;
    std::vector<PackageSourceInput> facade_inputs;
    StdSnapshot bundle;
};

// Share successful checks across packages in a single build. Each package
// must still match its own recorded digest for the shared input.
bool package_inputs_fresh(const PackageSnapshot& snapshot, const std::filesystem::path& root,
                          const std::filesystem::path& package_root, int64_t now_ns,
                          std::unordered_map<std::string, Digest>& verified);

Digest package_snapshot_context_digest(std::string_view summary_context,
                                       std::string_view package_id,
                                       const std::filesystem::path& package_root,
                                       const std::vector<PackageSnapshotDep>& upstream_deps = {});

std::optional<std::string> serialize_package_snapshot(
    const Digest& secret, const Digest& context_digest, std::string_view package_id,
    const std::filesystem::path& package_root, const SplitSurfaceHash& package_surface,
    const std::vector<PackageSnapshotDep>& upstream_deps, const Program& program);

std::optional<PackageSnapshot> parse_package_snapshot(const Digest& secret,
                                                      std::string_view expected_package_id,
                                                      const Digest& expected_context_digest,
                                                      std::string bytes,
                                                      size_t max_bytes = std_snapshot_max_bytes);

std::optional<PackageSnapshot> read_package_snapshot(const Digest& secret,
                                                     std::string_view expected_package_id,
                                                     const Digest& expected_context_digest,
                                                     const std::filesystem::path& file,
                                                     size_t max_bytes = std_snapshot_max_bytes);

bool write_package_snapshot(const std::filesystem::path& dir, std::string_view filename,
                            const std::string& bytes);

size_t hydrate_package_snapshot_program(
    Program& program, const PackageSnapshot& snapshot,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states = {},
    bool require_surface_match = false);

bool hydrate_package_snapshot_units(
    const PackageSnapshot& snapshot, const std::filesystem::path& package_root, Program& program,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states = {},
    bool require_surface_match = false, int64_t now_ns = std_snapshot_now_ns());

SplitSurfaceHash compute_package_split_surface(const Program& program, std::string_view package_id);
bool package_has_replace_bit(const Program& program, std::string_view package_id);
std::optional<std::vector<PackageSnapshotDep>> compute_package_snapshot_deps(
    const Program& program, std::string_view package_id,
    const std::unordered_map<std::string, std::pair<SplitSurfaceHash, bool>>& upstream_states,
    const std::unordered_map<std::string, Digest>& upstream_surface_keys);

Program load_program_with_pkg_snapshots(
    Source& entry, Module module, const std::filesystem::path& root, const SourcePlan* source_plan,
    const BuildConfig& build, const BodySkips* skips = nullptr,
    const StdSnapshot* std_snapshot = nullptr,
    const std::unordered_map<std::string, const PackageSnapshot*>* pkg_snapshots = nullptr,
    const std::unordered_map<std::string, std::filesystem::path>* pkg_roots = nullptr,
    bool decl_only_std = false, std::string_view root_pkg_label_override = {});

// L5.3 Part 1 internal frontend hooks (to be promoted into `crux.hpp` / `BuildConfig` in Part 2).
Module parse_decl_only(Source& source, const std::vector<Token>& tokens,
                       SyntaxLayout* layout = nullptr);
Program load_program_decl_only_std(Source& entry, Module module, const std::filesystem::path& root,
                                   const SourcePlan* source_plan, const BuildConfig& build,
                                   const BodySkips* skips = nullptr,
                                   const StdSnapshot* std_snapshot = nullptr);

} // namespace crux
