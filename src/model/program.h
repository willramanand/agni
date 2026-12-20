#ifndef AGNI_SRC_MODEL_PROGRAM_H_
#define AGNI_SRC_MODEL_PROGRAM_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/StringHash.hpp"
#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "model/ast.h"
#include "model/body_checks.h"
#include "model/declarations.h"
#include "model/deferred_checks.h"
#include "model/function.h"
#include "model/module.h"
#include "model/surface_hash.h"
#include "model/type.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "source/InputProbe.hpp"
#include "target.hpp"

namespace Agni {

struct ResolutionIndex;
struct BodySummaries;
struct CheckIndex;
struct StdSnapshot;
struct StdSnapshotHydration;

// The implicit move can allocate for std::map and std::set on MSVC.
// NOLINTNEXTLINE(bugprone-exception-escape)
struct Program {
  const TargetDescription* target = &host_target();
  // H5.1: what conditions selected against (`build.target` == `target` after a
  // load).
  BuildConfig build = {};
  std::vector<std::unique_ptr<Unit>> units;
  std::vector<size_t> order;
  std::unique_ptr<StringUnorderedMap<Structure*>> structures;
  std::unique_ptr<StringUnorderedMap<Enumeration*>> enumerations;

  // A generic enum bound alone does not identify a declaration.
  bool IsConcreteEnum(const Type& type) const {
    return type.form == Type::Named && enumerations &&
           enumerations->contains(type.name);
  }

  // Rebound from declarations on each check, including hydrated std units.
  std::array<const Structure*, k_LangItemSpecs.size()> lang_structs{};
  std::array<const Enumeration*, k_LangItemSpecs.size()> lang_enums{};
  std::array<const Interface*, k_LangItemSpecs.size()> lang_interfaces{};
  const Interface* lang_interface(LangItem id) const {
    return lang_interfaces[static_cast<size_t>(id)];
  }
  bool is_lang_item(LangItem id, const Interface* declaration) const {
    return declaration && lang_interface(id) == declaration;
  }
  LangItem operator_role(const Interface* declaration) const {
    if (declaration) {
      for (size_t i = static_cast<size_t>(LangItem::Add);
           i <= static_cast<size_t>(LangItem::IndexMut); ++i) {
        if (lang_interfaces[i] == declaration) {
          return static_cast<LangItem>(i);
        }
      }
    }
    return LangItem::Count;
  }
  std::array<const Function*, k_ReflectItems.size()> reflect_declarations{};
  ReflectRole reflect_role(const Function& f) const {
    return f.reflect_slot < reflect_declarations.size() &&
                   reflect_declarations[f.reflect_slot] == &f
               ? k_ReflectItems[f.reflect_slot].m_Role
               : ReflectRole::None;
  }
  std::array<const Function*, k_ContractItems.size()> contract_declarations{};
  ContractRole contract_role(const Function& f) const {
    return f.contract_slot < contract_declarations.size() &&
                   contract_declarations[f.contract_slot] == &f
               ? k_ContractItems[f.contract_slot].m_Role
               : ContractRole::None;
  }
  std::array<const Function*, k_BuiltinRoles.size()> builtin_declarations{};
  BuiltinFamily builtin_family(const Function& function) const {
    return function.builtin_slot < builtin_declarations.size() &&
                   builtin_declarations[function.builtin_slot] == &function
               ? function.bound_builtin()
               : BuiltinFamily::None;
  }
  BuiltinFamily builtin_family(const Module& owner,
                               std::string_view name) const {
    for (const auto& function : owner.functions) {
      if (function.builtin && function.name == name) {
        return builtin_family(function);
      }
    }
    return BuiltinFamily::None;
  }
  const Structure* lang_struct(LangItem id) const {
    return lang_structs[static_cast<size_t>(id)];
  }
  const Enumeration* lang_enum(LangItem id) const {
    return lang_enums[static_cast<size_t>(id)];
  }
  bool is_lang_item(LangItem id, const Structure* declaration) const {
    return declaration && lang_struct(id) == (declaration->instance_of
                                                  ? declaration->instance_of
                                                  : declaration);
  }
  bool is_lang_item(LangItem id, const Type& type) const {
    if (type.form != Type::Named || type.args || !lang_struct(id)) {
      return false;
    }
    const auto found = structures->find(type.name.str());
    return found != structures->end() && is_lang_item(id, found->second);
  }
  std::vector<std::unique_ptr<Enumeration>> result_shapes;
  // R4c c5 (D471): generic struct / enum instances (`Pair<u8, u64>`), one per
  // name; each is an ordinary nominal type in `structures` / `enumerations`
  // under its instance name.
  std::vector<std::unique_ptr<Structure>> structure_instances;
  // L2.1 (D633): canonical structural tuple structs `(A, B, ...)`, one per
  // distinct element tuple.
  std::vector<std::unique_ptr<Structure>> tuple_structures;
  std::vector<std::unique_ptr<Enumeration>> enumeration_instances;
  // R4d d3: capturing closures' environment structs (`mod.$closure<N>$env`),
  // made in bodies.
  std::vector<std::unique_ptr<Structure>> closure_environments;
  // R9 step 4: the `poll` methods of `async fn` operation types
  // (Function::async_poll).
  std::vector<std::unique_ptr<Function>> async_polls;
  // L-7 slice 3: every `const fn` by link name (registered when its unit's
  // bodies start), for the const_eval interpreter's calls; `const_ready` says
  // whether it may run.
  std::unordered_map<std::string, Function*> const_functions;
  // P1c 15: every file-system probe the loader made (path, result), replayed by
  // the no-op fast path (D42): a probe whose answer changes would resolve the
  // build differently.
  std::vector<InputProbe> inputs_log;
  // D779 hint (sv-std3): the editor's open text (SourceProvider overlay) of
  // each unloaded sealed_method_modules file, keyed by module name; the hint
  // reads it before the disk file.
  std::map<std::string, std::string, std::less<>> std_overlays;
  // Nominal copy/cleanup/result traits are settled; trait-dependent type checks
  // may run.
  bool traits_final = false;
  // Nonzero (unique per process) while check_borrows runs: scopes the TypeFlags
  // memos.
  uint64_t borrow_run = 0;
  // Per nominal type: exact storage, filled by the checker's layout pass before
  // traits_final, and (after traits_final) whether it holds an array by value.
  // Memoized because nested structs would otherwise be re-walked exponentially.
  std::unique_ptr<StringUnorderedMap<StorageLayout>> nominal_layouts;
  std::unique_ptr<StringUnorderedMap<bool>> nominal_contains_array;
  // Aggregate nesting depth per entry of nominal_layouts (the layout pass's
  // memo).
  std::unique_ptr<StringUnorderedMap<size_t>> nominal_depths;
  // The unit a check phase is visiting (null outside the phase loops): an
  // instance made while it is units[0] is the root's, even through another
  // unit's alias (root_made).
  const Unit* checking_unit = nullptr;
  // Editor root recheck (D241): every check phase ran over every unit /
  // the borrow pass ran over every unit's functions (their parameter
  // replacement bits are final). `checking_phase`: the phase resolving types
  // now (D242: constants run root last, signatures root first, bodies root
  // last, so phase + order say which unit resolves a shape first).
  // `root_rechecking`: recheck_root runs. `reclaim_failed`: the new root
  // resolved a shape a full check would have created otherwise (another creator
  // or spellings).
  static constexpr int phase_constants = 1, phase_signatures = 2,
                       phase_bodies = 3, phase_other = 4, phase_never = 5;
  // R5c.1 (D-R5c.10): the sealed std methods on built-in types by method name,
  // filled by the signature pass (shipped std units only; they live as long as
  // the program).
  StringUnorderedMap<std::vector<Function*>> sealed_methods;
  bool phases_complete = false;
  bool borrows_checked = false;
  bool instance_bounds_ready = false;  // D478, see instance_bound_checks
  int checking_phase = phase_other;
  // R4c c5: instances made after traits_final (in a body) wait here for their
  // layout until the outermost one has all its fields resolved
  // (`instance_nesting` counts the field resolutions in progress); the storage
  // checks of the types resolved meanwhile wait with them.
  int instance_nesting = 0;
  std::vector<std::string> unsettled_instances;
  std::vector<DeferredStorageCheck> deferred_storage;
  std::vector<DeferredCopyCheck> deferred_copy;
  std::vector<DeferredBoundCheck> deferred_bounds;
  std::shared_ptr<CapFormulaGraph> cap_formulas;
  // R4c c5 slice 3 (D478): concrete instances of a template with bounded
  // params, written before every impl was seen (`instance_bounds_ready` false),
  // wait here (name, use unit, use span) for their bound check.
  std::vector<std::tuple<std::string, Unit*, Span>> instance_bound_checks;
  // RF2.d.6: the same for a bounded generic alias used with concrete args
  // before then (alias, args, use unit, use span); its own bounds check at the
  // use, like an instance's.
  std::vector<std::tuple<const TypeAlias*, std::vector<Type>, Unit*, Span>>
      alias_bound_checks;
  // R4c c5: > 0 while a generic struct / enum template's own fields resolve
  // (instances over its parameters, `next: Opt<T>`, are check-only shapes
  // there).
  int template_fields = 0;
  bool root_rechecking = false;
  bool reclaim_failed = false;
  // R4c c5: forget_root_checking dropped instances, so the root recheck asks
  // for a full check.
  bool instances_forgotten = false;
  // R4c c3 (D115): the generic fn whose signature / body is being resolved; its
  // parameter names resolve to their opaque Type::Parameter types before module
  // lookup.
  const std::vector<GenericParam>* type_parameters = nullptr;
  // R4c c3 slice 2: each checked `impl I for T` as (interface, canonical target
  // name), for bound satisfaction at a generic call; and whether this check
  // builds an executable (a generic call then stays E0901 until c4 lowers
  // instances).
  std::set<std::pair<const Interface*, std::string>> conformances;
  // R5c.1 slice 3 (D-C294): a conditional conformance's per-parameter bounds
  // (index = the template's parameter); an instance conforms only when each arg
  // meets them.
  struct ConformanceBound {
    const Interface* iface = nullptr;
    std::vector<Type> arguments;
  };
  using ConformanceConditions = std::vector<std::vector<ConformanceBound>>;
  // Key the head by the same interface argument text as conformance_methods. A
  // conditional Eq<i32> must neither restrict nor relax the default Eq<Self>.
  using ConformanceHeads = std::map<std::string, ConformanceConditions>;
  std::map<std::pair<const Interface*, std::string>, ConformanceHeads>
      conformance_conditions;
  // The conformance / associated-type keys units[0]'s impls added: a root
  // recheck takes them back first (forget_root_checking), as it does the root
  // impls' methods.
  std::set<std::pair<const Interface*, std::string>> root_conformances,
      root_associated_types;
  // R4c c5 slice 2 (D475): each conformance's resolved associated types
  // (`T.Name` maps through these once T is concrete).
  std::map<std::pair<const Interface*, std::string>,
           std::map<std::string, Type>>
      associated_types;
  // R4-11 (D1011): each conformance's `const X.NAME` items (interface,
  // conformance key) -> name -> the constant; `T.NAME` in a generic body
  // resolves through it per instance.
  std::map<std::pair<const Interface*, std::string>,
           std::map<std::string, const Constant*>>
      associated_consts;
  std::set<std::pair<const Interface*, std::string>> root_associated_consts;
  // IS1 A2: the method that meets each requirement of a list-form conformance,
  // keyed by (interface, target key, interface type arguments as
  // written-resolved text, requirement); the value keeps the conformance's
  // module so a root recheck can drop its entries. Users: bound-call dispatch
  // (A6), LSP go-to-impl (C3), R4d vtables.
  std::map<std::tuple<const Interface*, std::string, std::string, std::string>,
           std::pair<Function*, const Module*>>
      conformance_methods;
  // IS1 A3 (E0418 across modules): the module declaring each (interface, target
  // key, interface args text) conformance, list or statement; pruned for the
  // root on recheck.
  std::map<std::tuple<const Interface*, std::string, std::string>,
           const Module*>
      conformance_homes;
  bool executable_build = false;
  bool library_build = false;
  // R6a.7 slice 3: the next resolve_type is the direct pointee of a raw
  // pointer, where a `c opaque` type is allowed (resolve_type consumes it).
  bool opaque_pointee = false;
  // Bounds for untrusted source (see resolve_type): resolve_type frames in
  // progress, and the deepest alias chain referenced by the alias being
  // resolved.
  size_t type_nesting = 0;
  size_t alias_level = 0;
  // Distinct type names spell their whole tree, so doubling aliases (`type B =
  // Result<A, A>`) make short source name exponentially long types. Uses are
  // free (interned, shared); the text of distinct names this check creates
  // (interned_type_name_bytes past type_name_bytes_start) is bounded relative
  // to the program: check() sets 16 bytes per source byte, at least 64 MiB. It
  // bounds amplification, never program size. A root recheck (D243) resets the
  // table first and starts from what the last full check spent
  // (`type_name_bytes_prior` = `type_name_bytes_full`: the imports and the root
  // it replaces), so the spend does not add up over rechecks; every check
  // leaves its total in `type_name_bytes_spent`.
  size_t type_name_bytes_start = 0;
  size_t type_name_bytes_prior = 0;
  size_t type_name_bytes_spent = 0;
  size_t type_name_bytes_full = 0;
  static constexpr size_t minimum_type_name_budget = size_t{1} << 26;
  static constexpr size_t type_name_bytes_per_source_byte = 16;
  size_t type_name_budget = minimum_type_name_budget;
  // R4c c5: bytes of the generic instance names made so far (spent from the
  // same budget).
  size_t instance_name_bytes = 0;
  // Per-use amplification of result tracking: borrow analysis and lowering
  // enumerate every nested result position of a value, and `type B = Result<A,
  // A>` (or a struct holding two fields of the previous level) doubles them per
  // level while storage stays small. One budget of one position per source byte
  // (at least 2^22) is spent by spelled alias uses (their structural
  // positions), spelled type uses (their nominal positions) and every checked
  // value and pattern binding (all positions, spelled or inferred). Uses inside
  // alias targets are not charged (only their final uses are expanded).
  // `root_result_positions`: the part units[0] spent, which a root recheck
  // gives back (D243).
  size_t alias_result_positions = 0;
  size_t root_result_positions = 0;
  size_t std_result_positions = 0;
  size_t alias_targets_resolving = 0;
  // Set only inside resolve_type_reference (editor navigation): type resolution
  // then returns poisoned nominal types instead of throwing Poisoned, so hover
  // / definition still reach them; checking never sees it set.
  bool navigating = false;
  bool strict_capability_promises = false;
  static constexpr size_t minimum_alias_result_budget = size_t{1} << 22;
  size_t alias_result_budget = minimum_alias_result_budget;
  // Result positions per distinct type, by TypeName::memo_key() (the TypeName
  // keeps LongTypeName* alive). Behind a pointer (created on first use), like
  // the maps above, so moving a Program cannot throw.
  std::unique_ptr<std::unordered_map<uint64_t, std::pair<TypeName, size_t>>>
      result_position_memo;
  // Per distinct parameter-free type, after traits_final (a memo: filled
  // through const Program&).
  mutable std::unique_ptr<std::unordered_map<uint64_t, TypeFacts>> type_facts;
  // deep_interface_hash memo by unit index ("" = not yet computed); filled
  // through const Program&, so call it on one thread (before any worker pool
  // starts).
  mutable std::unique_ptr<std::vector<std::string>> deep_interface_hashes;
  // interface_surface_hash memo by unit index ("" = not yet computed) and the
  // units of each module name; same single-thread rule as
  // deep_interface_hashes.
  struct InterfaceSurfaces {
    std::vector<std::string> hashes;
    // L4.4: 4-facet split hashes (`decl`, `layout`, `borrow_export`,
    // `inline_body`) and per-unit replace bits indexed alongside `hashes`.
    std::vector<SplitSurfaceHash> split_hashes;
    std::vector<uint8_t> replace_bits;
    // P2 b1: fingerprint() of each hashed unit's interface_text and that text's
    // size
    // ("" = not computed), so metadata.json need not format the interfaces
    // again.
    std::vector<std::pair<std::string, size_t>> interface_fingerprints;
    StringUnorderedMap<std::vector<size_t>> units_by_module;
  };
  mutable std::unique_ptr<InterfaceSurfaces> interface_surfaces;
  // L4.4: per-unit consumed facet masks (`consumed_surfaces[importer][imported]
  // -> bitmask`), persisted across `interface_surfaces.reset()` and populated
  // by checker/summary replay.
  mutable std::vector<std::unordered_map<size_t, uint8_t>> consumed_surfaces;
  // L-OWN.8: package-internal inferred receiver-view summary edges verified
  // across modules.
  mutable uint64_t summary_view_edges = 0;
  // L4.3 Part 2: checker-phase concrete generic instance verdict hits and
  // misses, and preloaded
  // `.iver` pass/fail verdicts (`instance_id -> verified digests`).
  struct VerifiedInstanceVerdict {
    Digest verdict_key{};
    Digest template_digest{};
    Digest layout_digest{};
    Digest impl_digest{};
    Digest const_digest{};
    bool passed = false;
    bool is_async = false;
  };
  mutable uint64_t instance_verdict_checker_hits = 0;
  mutable uint64_t instance_verdict_checker_misses = 0;
  std::unordered_map<std::string, VerifiedInstanceVerdict>
      verified_instance_verdicts;
  // P2 b4 (src/model/body_summaries.h): the build's module summaries (owned by the
  // driver; null = off) and a count of program-wide effects a body check made
  // (instances, closure environments, result shapes, async frames); a plain
  // body that changes it is never summarized.
  BodySummaries* body_summaries = nullptr;
  uint64_t body_effects = 0;
  // Optional editor output: when set, checking records use-site -> declaration
  // links.
  ResolutionIndex* resolutions = nullptr;
  // Phase 4A: storage of non-root units' const_for/generic_edges/static_assert
  // checks so daemon root-only rechecks and `std.cxmod` hydration still
  // validate user conformances against non-root defaults. When compiling a
  // dependency snapshot, its entry module is also a non-root unit from the
  // consuming project's perspective.
  std::shared_ptr<ProgramBodyChecks> non_root_body_checks;
  // Phase 4A: set when partition() mutates Program via async_instance /
  // RemeasureAsyncFrames (which store pointers into transient
  // Partition::instances), disqualifying WarmProgramCache.
  bool partition_mutated_async = false;
  // Phase 5B: true if any unit's checked body contains a `Stmt::ConstFor`,
  // letting reachability skip whole-AST `contains_const_for` pre-scans on
  // programs without compile-time reflection loops.
  bool has_const_for = false;
  // Phase 8A: true when >= 1 `shipped_std` unit in `program` was hydrated from
  // `std.cxmod`.
  bool has_snapshot_hydrated = false;
  // Phase 8A: set when a non-hydrated unit reuses a hydrated parametric stdlib
  // instance whose parameter traits differ from the requested arguments,
  // triggering a clean full-check fallback.
  bool snapshot_reclaim_failed = false;
  // Phase 8A: transient per-unit fixup data collected while hydrating units
  // from `std.cxmod` during `load_program` (cleared once
  // `HydrateStdSnapshotProgram` completes).
  std::shared_ptr<StdSnapshotHydration> snapshot_hydration;
  // Phase 5B: transient O(1) lookup index active only while run_phases()
  // executes (null outside).
  const CheckIndex* check_index = nullptr;
};
// RF2.d.5 (F-038, D-C387): a library's C API = the `export C fn`s of the root
// package (the package of units[0]). A dependency package's `export C fn` keeps
// its C symbol and calling convention (C code in the program links to it) but
// is no DLL / .so export and stays out of
// `--emit-header`, so a dependency's C callbacks cannot leak their types into
// the header.
inline bool library_export(const Program& program, const Unit& unit,
                           const Function& f) {
  return f.c_abi == Function::CAbi::Export && !f.instance &&
         !unit.shipped_std &&
         (program.units.empty() ||
          unit.package_id == program.units[0]->package_id);
}

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_PROGRAM_H_
