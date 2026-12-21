#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

struct Program;
struct Module;
auto InterfaceText(const Module& module) -> std::string;

// The unit's public interface folded with those of everything it imports,
// transitively (P1c 14a): BLAKE3("agni-deep-16\n" + <interface_text byte count>
// + "\n" + interface_text + the deep hash of each distinct direct import, in
// deep_import_order), 64 hex digits. Equal deep hashes = the unit's own
// interface and every interface it can observe are unchanged, so dependents
// need no rebuild. Independent of unit indices (adding an unrelated module
// shifts them, not the hash). Valid after check(); memoized in
// program.deep_interface_hashes (not thread-safe). An import cycle
// (load_program rejects them first) returns an error.
auto DeepInterfaceHash(const Program& program, size_t unit)
    -> std::expected<std::reference_wrapper<const std::string>, std::string>;
// P2 b5 early cutoff (D-P2.3): the part of the program a direct importer of
// `unit` can observe through it. BLAKE3("agni-iface-5\n" + <text byte count> +
// "\n" + text) + the sorted surface hashes of every unit the text names, 64 hex
// digits; text = interface_text + "reexports\n" + the `pub import` identities.
// A unit is named when a `module.Item` spelling in interface_text has its
// module name as a dot prefix or its first segment is one of the unit's import
// aliases (module or symbol), and every `pub import` names its defining unit by
// index (structural, not spelled); only already-hashed units count, and the
// walk hashes every import (deep_import_order) first, so each named import
// ancestor is folded. A unit with a `const fn` folds all its direct imports
// (bodies run for importers). Unlike the deep hash, an import the interface
// never names stays out: an implementation-only dependency's edit stops at its
// direct importers. Memoized in program.interface_surfaces (not thread-safe);
// an import cycle returns an error.
auto InterfaceSurfaceHash(const Program& program, size_t unit)
    -> std::expected<std::reference_wrapper<const std::string>, std::string>;
// L4.4: per-unit split surface hashes, replace bits, stable unit surface key,
// and consumed mask recording.
auto UnitSplitSurfaceHash(const Program& program, size_t unit) -> std::expected<SplitSurfaceHash, std::string>;
auto UnitHasReplaceBit(const Program& program, size_t unit) -> bool;
auto UnitSurfaceKey(const Program& program, size_t unit) -> Digest;
void RecordConsumedSurface(const Program& program, size_t importer, size_t imported, uint8_t mask);
auto CollectConsumedSurfaces(const Program& program) -> std::expected<void, std::string>;
// Phase 5B: fills program.interface_surfaces for all units in parallel across
// `workers` threads before concurrent unit_input_digest calls read it. Exact
// match with serial interface_surface_hash.
auto PrecomputeInterfaceSurfaces(const Program& program, size_t workers) -> std::expected<void, std::string>;
// The unit's distinct direct imports (unit indices) in a stable order: module
// name, then package id, then source path, never unit index. Build-cache keys
// fold import deep hashes in this order.
auto DeepImportOrder(const Program& program, size_t unit) -> std::expected<std::vector<size_t>, std::string>;
// What the unit's symbol imports resolve to, one line each: alias, kind,
// defining package id + module + item name (through `pub import` chains,
// R5.3d). `reexported_only` keeps the `pub import` bindings (the unit's
// interface); false keeps all (the importer's own cache key).
auto ImportedSymbolIdentities(const Program& program, size_t unit, bool reexportedOnly)
    -> std::expected<std::string, std::string>;

} // namespace Agni
