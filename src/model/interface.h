#ifndef AGNI_SRC_MODEL_INTERFACE_H_
#define AGNI_SRC_MODEL_INTERFACE_H_

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "model/surface_hash.h"

namespace Agni {

struct Program;
struct Module;
std::string interface_text(const Module& module);

// The unit's public interface folded with those of everything it imports,
// transitively (P1c 14a): BLAKE3("crux-deep-16\n" + <interface_text byte count>
// + "\n" + interface_text + the deep hash of each distinct direct import, in
// deep_import_order), 64 hex digits. Equal deep hashes = the unit's own
// interface and every interface it can observe are unchanged, so dependents
// need no rebuild. Independent of unit indices (adding an unrelated module
// shifts them, not the hash). Valid after check(); memoized in
// program.deep_interface_hashes (not thread-safe). An import cycle
// (load_program rejects them first) returns an error.
std::expected<std::reference_wrapper<const std::string>, std::string>
deep_interface_hash(const Program& program, size_t unit);
// P2 b5 early cutoff (D-P2.3): the part of the program a direct importer of
// `unit` can observe through it. BLAKE3("crux-iface-5\n" + <text byte count> +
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
std::expected<std::reference_wrapper<const std::string>, std::string>
interface_surface_hash(const Program& program, size_t unit);
// L4.4: per-unit split surface hashes, replace bits, stable unit surface key,
// and consumed mask recording.
std::expected<SplitSurfaceHash, std::string> unit_split_surface_hash(
    const Program& program, size_t unit);
bool unit_has_replace_bit(const Program& program, size_t unit);
Digest unit_surface_key(const Program& program, size_t unit);
void record_consumed_surface(const Program& program, size_t importer,
                             size_t imported, uint8_t mask);
std::expected<void, std::string> collect_consumed_surfaces(
    const Program& program);
// Phase 5B: fills program.interface_surfaces for all units in parallel across
// `workers` threads before concurrent unit_input_digest calls read it. Exact
// match with serial interface_surface_hash.
std::expected<void, std::string> precompute_interface_surfaces(
    const Program& program, size_t workers);
// The unit's distinct direct imports (unit indices) in a stable order: module
// name, then package id, then source path, never unit index. Build-cache keys
// fold import deep hashes in this order.
std::expected<std::vector<size_t>, std::string> deep_import_order(
    const Program& program, size_t unit);
// What the unit's symbol imports resolve to, one line each: alias, kind,
// defining package id + module + item name (through `pub import` chains,
// R5.3d). `reexported_only` keeps the `pub import` bindings (the unit's
// interface); false keeps all (the importer's own cache key).
std::expected<std::string, std::string> imported_symbol_identities(
    const Program& program, size_t unit, bool reexported_only);

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_INTERFACE_H_
