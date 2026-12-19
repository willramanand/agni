#pragma once
#include "base/cancellation.h"
#include "base/digest.h"
#include "base/interner.h"
#include "base/string_hash.h"
#include "builtin_roles.hpp"
#include "capabilities.hpp"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "lang_items.hpp"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/borrow_traits.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/return_move.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/surface_hash.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_name.h"
#include "model/wide_constant.h"
#include "platform/file_stat.h"
#include "protocol/json_string.h"
#include "source/input_probe.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "support/fingerprint.h"
#include "support/parse_count.h"
#include "support/tool_name.h"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/literals.h"
#include "syntax/token.h"
#include "syntax/trivia.h"
#include "target.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace crux {

struct Module {
    // Declared FIRST so reverse member destruction frees ASTs BEFORE releasing arenas.
    std::shared_ptr<AstArena> arena;
    std::vector<std::shared_ptr<AstArena>> retained_arenas;
    std::string name;
    // Set on a written `module std[::...];` before package qualification. Snapshots
    // only hydrate shipped std, which never needs this diagnostic location.
    Span declared_std_root;
    std::vector<Function> functions;
    // UA.4: per-conformance forwarding methods synthesized for inherited interface default bodies
    // (heap-allocated so Function* never invalidates after creation).
    std::vector<std::unique_ptr<Function>> synthesized_methods;
    std::vector<Constant> constants;
    std::vector<TypeAlias> aliases;
    std::vector<Import> imports;
    std::vector<Structure> structures;
    std::vector<Enumeration> enumerations;
    std::vector<GlobalDeclaration> globals;
    std::vector<Interface> interfaces;
    // SO.2 D939: top-level names declared `pub(std)` (public to shipped std units only) -> the
    // written `pub(std)`. Other units naming one get E0111; only shipped std may declare one.
    // Sorted by name (a vector keeps Module's move noexcept; std::map's is not on MSVC).
    std::vector<std::pair<std::string, Span>> std_only;
    // D1106: top-level names (and methods, `T.m`) declared `pub(pkg)`: public to the modules of
    // the defining package only (E0111 from any other package). Sorted like std_only.
    std::vector<std::pair<std::string, Span>> pkg_only;
    static bool listed(const std::vector<std::pair<std::string, Span>>& names,
                       std::string_view key) {
        auto at = std::lower_bound(names.begin(), names.end(), key,
                                   [](const auto& e, std::string_view n) { return e.first < n; });
        return at != names.end() && at->first == key;
    }
    static void list(std::vector<std::pair<std::string, Span>>& names, const std::string& key,
                     Span written) {
        auto at = std::lower_bound(names.begin(), names.end(), key,
                                   [](const auto& e, const std::string& n) { return e.first < n; });
        if (at == names.end() || at->first != key) {
            names.emplace(at, key, written);
        }
    }
    bool is_std_only(std::string_view key) const {
        return listed(std_only, key);
    }
    void add_std_only(const std::string& key, Span written) {
        list(std_only, key, written);
    }
    bool is_pkg_only(std::string_view key) const {
        return !pkg_only.empty() && listed(pkg_only, key);
    }
    std::vector<StatementRecord> statement_records;
    // IS1 A1: conformance list items + statements, and module-scope `type T.Name = X;`.
    std::vector<ConformanceDecl> conformances;
    std::vector<AssociatedDefinition> associated_definitions;
    // IS1 A8 (D727): `fn Holder<T>.I<A>.m` / `type Holder<T>.I<A>.Name` heads (owner args
    // skipped by the parser); the checker rejects each with E0419.
    struct ExplicitOwnerArgs {
        std::string owner;      // as written: `Holder`, `q::Holder`
        std::string suggestion; // the head without the args: `fn Holder.I<A>.m`
        Span span;              // the written `<..>`
        // RF2.d.3 (D1071): a bare re-spell `fn Owner<T, U>.m` (names only): accepted when the
        // owner declares a `linear` param, as a member narrowed to non-linear arguments.
        std::vector<std::string> respell;
    };
    std::vector<ExplicitOwnerArgs> explicit_owner_args;
    // H2.3a: module-level `static_assert(cond, "msg");` items, each a Call the checker folds.
    std::vector<StaticAssertion> static_asserts;
    // Name -> position in `constants` / `aliases`, filled by the checker's declare pass so
    // lookups stay logarithmic on large (untrusted) modules. Boxed: Module moves stay noexcept.
    std::unique_ptr<StringUnorderedMap<size_t>> constant_index, alias_index;
    Span doc = {}; // `///` block directly above (doc::attach_doc_comments); empty = none
    // L4: every `@build::embed` / `@build::embed_text` literal the parser made (embed_pending),
    // in source order; load_program reads each file into its node. `start` = the node's first
    // byte: parser recovery drops the sites of the nodes it discards, and the loader skips (never
    // touches) a site inside an inactive `@target` span, whose declaration select_target freed.
    struct EmbedSite {
        Expr* node;
        size_t start;
    };
    std::vector<EmbedSite> embeds = {};
    // H5.4: block statements (`@target::os("windows") { .. }`) and H5.4b match arms under
    // conditions, inner sites before the ones holding them; select_target empties inactive
    // blocks and drops inactive arms (an arm's conditions live on the arm).
    struct ConditionBlock {
        std::vector<TargetPredicate> conditions;
        Stmt* block = nullptr;
        Expr* match = nullptr;
        MatchArm* arm = nullptr;
        // Source start of the block / arm: parser recovery drops the sites of nodes it frees.
        size_t start = 0;
    };
    std::vector<ConditionBlock> condition_blocks = {};
    // H5.3a slice 2 (D-H5.8): set by select_target: the sorted distinct build evaluations this
    // module's selection read (`feature:x=1`, `profile:bench=0`); hashed into its CGU key, so a
    // feature toggle rebuilds only the units it gates. Target predicates are keyed by target.
    std::vector<std::string> condition_inputs = {};
    // RF1.b (D1030): `@target::..` conditions before `module` gate the whole module; false ->
    // select_target empties it (`inactive`: no declarations, no imports opened).
    std::vector<TargetPredicate> target_conditions = {};
    bool inactive = false;
};
struct Unit {
    Source* source;
    std::unique_ptr<Source> storage;
    Module module;
    std::map<std::string, size_t> imports;
    std::map<std::string, size_t> import_paths;
    // D1105 (W0922): imported modules a method resolved through without the source naming
    // them (an impl / conformance statement found via a module import, D569). Written by the
    // unit's own checker only; the unused-import lint reads it after the check.
    std::vector<const Module*> implicit_import_uses;
    struct ImportedSymbol {
        enum Kind { Structure, Enumeration, Function, Constant, Alias, Interface, Static } kind;
        size_t unit; // the defining unit, also through `pub import` re-exports (R5.3d)
        std::string name;
        Span declaration_span, import_span;
        bool reexported = false; // bound by `pub import`: importers of this unit may name it
    };
    std::map<std::string, ImportedSymbol> imported_symbols;
    std::map<std::string, ImportedSymbol> symbol_paths;
    // Public aliases bind to the role whose declaration lives in the hidden leaf.
    std::map<std::string, LangItem> builtin_types;
    std::string package_id;
    // Loaded from the shipped stdlib/ (D554): only these units reach std-internal primitives
    // such as the unchecked StringView retype (D556).
    bool shipped_std = false;
    // Phase 8A: true when this `shipped_std` unit was hydrated from a verified binary
    // `std.cxmod` snapshot (already target-selected, checked, and borrow-checked).
    bool snapshot_hydrated = false;
    std::vector<Span> inactive_spans;
    // The path runtime panics print: relative to the unit's module root, `/` separators
    // (load_program fills it; empty -> lowering uses source->path).
    std::string runtime_path;
    // Editor loads only (a SourceProvider given): the disk file's (size, write time), equal
    // just before and just after the loader read it, so a write during the read cannot hide
    // behind a later stamp (D241 root recheck base). Unset for open documents, the CLI, or
    // when the two stamps differ.
    struct DiskStamp {
        uintmax_t size = 0;
        std::filesystem::file_time_type time{};
    };
    std::optional<DiskStamp> disk_stamp;
    // Phase 4A: FileStatMeta captured when this unit's bytes were read (for mid-build edit
    // detection before storing into WarmProgramCache).
    std::optional<FileStatMeta> read_stat;
    // L4 (D642): the files this unit's `@build::embed` literals read (canonical path, bytes), in
    // source order. Their bytes join the unit's CGU key and the no-op input manifest.
    struct EmbeddedFile {
        std::string path, bytes;
    };
    std::vector<EmbeddedFile> embedded;
    // Snapshot accounting, written only by the serial checker and worker commit.
    // Package snapshots include just the units they own, never their dependencies.
    mutable size_t package_result_positions = 0;
};
// D1106: `pub(pkg)` scope. The shipped std is one package of its own, apart from the package
// being built (single-file builds give both an empty id).
inline bool same_package(const Unit& a, const Unit& b) {
    return a.shipped_std == b.shipped_std && (a.shipped_std || a.package_id == b.package_id);
}
struct CompilerPackage {
    std::filesystem::path root, source_root, entry;
    // name/version: optional plan fields; label: the runtime panic path prefix (source_plan.cpp).
    std::string name, version, label;
    std::map<std::string, std::string> dependencies;
    // H5.3a slice 2 (plan schema 2): sorted enabled / declared feature names of this package.
    std::vector<std::string> features, declared_features;
    // Tree moves allocate under the Windows debug STL. Keep these small input records copyable.
    CompilerPackage() = default;
    CompilerPackage(const CompilerPackage&) = default;
    CompilerPackage& operator=(const CompilerPackage&) = default;
};
struct SourcePlan {
    std::string entry_package, identity;
    // H5.3a slice 2: the active profile chain (`bench`, `release`); empty = by --release.
    std::vector<std::string> profiles;
    std::map<std::string, CompilerPackage> packages;
    SourcePlan() = default;
    SourcePlan(const SourcePlan&) = delete;
    SourcePlan& operator=(const SourcePlan&) = delete;
};
// Reads and resolves the plan at `path`; with `text`, parses those bytes as that file's (Agni's
// in-process no-op check, D70: the plan it would write, before writing it).
std::unique_ptr<SourcePlan> read_source_plan(Source& diagnostics, const std::filesystem::path& path,
                                             const std::string* text = nullptr);
// Clears a name / version outside the label form and sets each package's runtime path label:
// the name, `name@version` when names repeat, else the identity (read_source_plan, the editor).
void assign_package_labels(SourcePlan& plan);
// Project builds prefix module and type names with a package identity (`p_<hash>.lib.Point`).
// Users never read identities (D237). PackageSpellings say what each identity of one plan reads
// as - nothing for the entry package (`main.Point`, as in a single-file build), its label for a
// dependency (`dep::lib.Point`). A label that is the identity itself becomes `name@version#n` /
// `package#n`. Which package is the entry differs per plan (the editor makes the open file's
// package the entry), so spellings belong to a plan, never to the process.
struct PackageSpelling {
    std::string label;
    bool entry = false;
};
using PackageSpellings = std::map<std::string, PackageSpelling, std::less<>>;
std::shared_ptr<const PackageSpellings> package_spellings(const SourcePlan& plan);
// Process default for the CLI, which holds one plan; thread-safe. Used only while no scope below
// is bound on the calling thread.
void register_package_names(const SourcePlan& plan);
void clear_package_names();
// Binds `spellings` for user_text / display_name on this thread until destroyed (the editor binds
// the analysis's own plan around an analysis, a request and a publish).
class PackageSpellingScope {
  public:
    explicit PackageSpellingScope(std::shared_ptr<const PackageSpellings> spellings);
    ~PackageSpellingScope();
    PackageSpellingScope(const PackageSpellingScope&) = delete;
    PackageSpellingScope& operator=(const PackageSpellingScope&) = delete;

  private:
    std::shared_ptr<const PackageSpellings> previous;
};
// Switches the binding inside a scope (a request that re-analyzes its document).
void set_package_spellings(std::shared_ptr<const PackageSpellings> spellings);
// `text` with every registered identity spelled for users: `<id>.` -> `` (entry) or `label::`,
// a bare identity -> its label. Diagnostics pass through it on the way out (CLI text + JSON, LSP).
std::string user_text(std::string_view text);
// Internal dotted name -> user spelling with `::` (hover, completion, signatures, symbols).
std::string display_name(std::string_view internal);
// Trait-dependent facts of one distinct type (checker.cpp type_facts), memoized per name
// identity; `name` keeps that identity alive.
struct TypeFacts {
    TypeName name;
    std::optional<StorageLayout> layout;
    Caps caps;
    bool parameter_free = true;
    bool storage_valid = false;            // passed validate_array_storage
    std::optional<size_t> nominal_results; // nominal_result_positions
};
// A storage check on a resolved type that waits for the layouts of the instances being made
// (Program::deferred_storage).
struct DeferredStorageCheck {
    Type type;
    Span span;
    Unit* unit;
    bool allow_uninit = false;
};
// One successful bound check can have several provisional Copy arguments.
// Preserve their order and the original use, including for a generic alias.
struct DeferredCopyCheck {
    Unit* unit;
    Span span;
    std::string owner;
    std::vector<std::pair<std::string, Type>> arguments;
};
struct DeferredBoundCheck {
    Unit* unit;
    Span span;
    std::string owner;
    const std::vector<GenericParam>* generics = nullptr;
    std::vector<Type> args;
    std::vector<size_t> param_indices;
};
struct ResolutionIndex;
struct BodySummaries;
struct CheckIndex;
struct StdSnapshot;
struct StdSnapshotHydration;

// Phase 4A / Phase 8A: non-root / hydrated stdlib units' deferred body checks (`const for`,
// generic call edges, deferred `static_assert`s), shared between `checker.cpp` and `std_snapshot`.
struct ProgramConstForReq {
    const Function* fn = nullptr;
    Type target;
    GenericParam bound;
    Span loop_span;
    std::string site_module;
    bool is_enum = false;
};
struct ProgramStaticAssertReq {
    const Function* fn = nullptr;
    const Expr* condition = nullptr;
    std::string message;
    std::string site_module;
    std::shared_ptr<Expr> owned_condition = {}; // populated when hydrated from `std.cxmod`
};
struct ProgramGenericCallEdge {
    const Function* caller = nullptr;
    const Function* callee = nullptr;
    std::vector<Type> args;
};
struct ProgramBodyChecks {
    std::vector<ProgramConstForReq> const_for_reqs;
    std::vector<ProgramGenericCallEdge> generic_edges;
    std::vector<ProgramStaticAssertReq> static_assert_reqs;
};
// Implicit move: conformances, root_conformances, associated_types, ... (as Partition, cgu.hpp).
// NOLINTNEXTLINE(bugprone-exception-escape): std::set / std::map move allocates on MSVC
struct Program {
    const TargetDescription* target = &host_target();
    // H5.1: what conditions selected against (`build.target` == `target` after a load).
    BuildConfig build = {};
    std::vector<std::unique_ptr<Unit>> units;
    std::vector<size_t> order;
    std::unique_ptr<StringUnorderedMap<Structure*>> structures;
    std::unique_ptr<StringUnorderedMap<Enumeration*>> enumerations;
    // Rebound from declarations on each check, including hydrated std units.
    std::array<const Structure*, lang_item_specs.size()> lang_structs{};
    std::array<const Enumeration*, lang_item_specs.size()> lang_enums{};
    std::array<const Interface*, lang_item_specs.size()> lang_interfaces{};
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
    std::array<const Function*, reflect_items.size()> reflect_declarations{};
    ReflectRole reflect_role(const Function& f) const {
        return f.reflect_slot < reflect_declarations.size() &&
                       reflect_declarations[f.reflect_slot] == &f
                   ? reflect_items[f.reflect_slot].role
                   : ReflectRole::None;
    }
    std::array<const Function*, contract_items.size()> contract_declarations{};
    ContractRole contract_role(const Function& f) const {
        return f.contract_slot < contract_declarations.size() &&
                       contract_declarations[f.contract_slot] == &f
                   ? contract_items[f.contract_slot].role
                   : ContractRole::None;
    }
    std::array<const Function*, builtin_roles.size()> builtin_declarations{};
    BuiltinFamily builtin_family(const Function& function) const {
        return function.builtin_slot < builtin_declarations.size() &&
                       builtin_declarations[function.builtin_slot] == &function
                   ? function.bound_builtin()
                   : BuiltinFamily::None;
    }
    BuiltinFamily builtin_family(const Module& owner, std::string_view name) const {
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
        return declaration &&
               lang_struct(id) ==
                   (declaration->instance_of ? declaration->instance_of : declaration);
    }
    bool is_lang_item(LangItem id, const Type& type) const {
        if (type.form != Type::Named || type.args || !lang_struct(id)) {
            return false;
        }
        const auto found = structures->find(type.name.str());
        return found != structures->end() && is_lang_item(id, found->second);
    }
    std::vector<std::unique_ptr<Enumeration>> result_shapes;
    // R4c c5 (D471): generic struct / enum instances (`Pair<u8, u64>`), one per name; each is
    // an ordinary nominal type in `structures` / `enumerations` under its instance name.
    std::vector<std::unique_ptr<Structure>> structure_instances;
    // L2.1 (D633): canonical structural tuple structs `(A, B, ...)`, one per distinct element
    // tuple.
    std::vector<std::unique_ptr<Structure>> tuple_structures;
    std::vector<std::unique_ptr<Enumeration>> enumeration_instances;
    // R4d d3: capturing closures' environment structs (`mod.$closure<N>$env`), made in bodies.
    std::vector<std::unique_ptr<Structure>> closure_environments;
    // R9 step 4: the `poll` methods of `async fn` operation types (Function::async_poll).
    std::vector<std::unique_ptr<Function>> async_polls;
    // L-7 slice 3: every `const fn` by link name (registered when its unit's bodies start),
    // for the const_eval interpreter's calls; `const_ready` says whether it may run.
    std::unordered_map<std::string, Function*> const_functions;
    // P1c 15: every file-system probe the loader made (path, result), replayed by the no-op
    // fast path (D42): a probe whose answer changes would resolve the build differently.
    std::vector<InputProbe> inputs_log;
    // D779 hint (sv-std3): the editor's open text (SourceProvider overlay) of each unloaded
    // sealed_method_modules file, keyed by module name; the hint reads it before the disk file.
    std::map<std::string, std::string, std::less<>> std_overlays;
    // Nominal copy/cleanup/result traits are settled; trait-dependent type checks may run.
    bool traits_final = false;
    // Nonzero (unique per process) while check_borrows runs: scopes the TypeFlags memos.
    uint64_t borrow_run = 0;
    // Per nominal type: exact storage, filled by the checker's layout pass before traits_final,
    // and (after traits_final) whether it holds an array by value. Memoized because nested
    // structs would otherwise be re-walked exponentially.
    std::unique_ptr<StringUnorderedMap<StorageLayout>> nominal_layouts;
    std::unique_ptr<StringUnorderedMap<bool>> nominal_contains_array;
    // Aggregate nesting depth per entry of nominal_layouts (the layout pass's memo).
    std::unique_ptr<StringUnorderedMap<size_t>> nominal_depths;
    // The unit a check phase is visiting (null outside the phase loops): an instance made
    // while it is units[0] is the root's, even through another unit's alias (root_made).
    const Unit* checking_unit = nullptr;
    // Editor root recheck (D241): every check phase ran over every unit /
    // the borrow pass ran over every unit's functions (their parameter replacement bits are
    // final). `checking_phase`: the phase resolving types now (D242: constants run root last,
    // signatures root first, bodies root last, so phase + order say which unit resolves a
    // shape first). `root_rechecking`: recheck_root runs. `reclaim_failed`: the new root
    // resolved a shape a full check would have created otherwise (another creator or
    // spellings).
    static constexpr int phase_constants = 1, phase_signatures = 2, phase_bodies = 3,
                         phase_other = 4, phase_never = 5;
    // R5c.1 (D-R5c.10): the sealed std methods on built-in types by method name, filled by the
    // signature pass (shipped std units only; they live as long as the program).
    StringUnorderedMap<std::vector<Function*>> sealed_methods;
    bool phases_complete = false;
    bool borrows_checked = false;
    bool instance_bounds_ready = false; // D478, see instance_bound_checks
    int checking_phase = phase_other;
    // R4c c5: instances made after traits_final (in a body) wait here for their layout until the
    // outermost one has all its fields resolved (`instance_nesting` counts the field resolutions
    // in progress); the storage checks of the types resolved meanwhile wait with them.
    int instance_nesting = 0;
    std::vector<std::string> unsettled_instances;
    std::vector<DeferredStorageCheck> deferred_storage;
    std::vector<DeferredCopyCheck> deferred_copy;
    std::vector<DeferredBoundCheck> deferred_bounds;
    std::shared_ptr<CapFormulaGraph> cap_formulas;
    // R4c c5 slice 3 (D478): concrete instances of a template with bounded params, written
    // before every impl was seen (`instance_bounds_ready` false), wait here (name, use unit,
    // use span) for their bound check.
    std::vector<std::tuple<std::string, Unit*, Span>> instance_bound_checks;
    // RF2.d.6: the same for a bounded generic alias used with concrete args before then
    // (alias, args, use unit, use span); its own bounds check at the use, like an instance's.
    std::vector<std::tuple<const TypeAlias*, std::vector<Type>, Unit*, Span>> alias_bound_checks;
    // R4c c5: > 0 while a generic struct / enum template's own fields resolve (instances over
    // its parameters, `next: Opt<T>`, are check-only shapes there).
    int template_fields = 0;
    bool root_rechecking = false;
    bool reclaim_failed = false;
    // R4c c5: forget_root_checking dropped instances, so the root recheck asks for a full check.
    bool instances_forgotten = false;
    // R4c c3 (D115): the generic fn whose signature / body is being resolved; its parameter
    // names resolve to their opaque Type::Parameter types before module lookup.
    const std::vector<GenericParam>* type_parameters = nullptr;
    // R4c c3 slice 2: each checked `impl I for T` as (interface, canonical target name), for
    // bound satisfaction at a generic call; and whether this check builds an executable (a
    // generic call then stays E0901 until c4 lowers instances).
    std::set<std::pair<const Interface*, std::string>> conformances;
    // R5c.1 slice 3 (D-C294): a conditional conformance's per-parameter bounds (index = the
    // template's parameter); an instance conforms only when each arg meets them.
    struct ConformanceBound {
        const Interface* iface = nullptr;
        std::vector<Type> arguments;
    };
    using ConformanceConditions = std::vector<std::vector<ConformanceBound>>;
    // Key the head by the same interface argument text as conformance_methods. A
    // conditional Eq<i32> must neither restrict nor relax the default Eq<Self>.
    using ConformanceHeads = std::map<std::string, ConformanceConditions>;
    std::map<std::pair<const Interface*, std::string>, ConformanceHeads> conformance_conditions;
    // The conformance / associated-type keys units[0]'s impls added: a root recheck takes
    // them back first (forget_root_checking), as it does the root impls' methods.
    std::set<std::pair<const Interface*, std::string>> root_conformances, root_associated_types;
    // R4c c5 slice 2 (D475): each conformance's resolved associated types (`T.Name` maps
    // through these once T is concrete).
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, Type>>
        associated_types;
    // R4-11 (D1011): each conformance's `const X.NAME` items (interface, conformance key) ->
    // name -> the constant; `T.NAME` in a generic body resolves through it per instance.
    std::map<std::pair<const Interface*, std::string>, std::map<std::string, const Constant*>>
        associated_consts;
    std::set<std::pair<const Interface*, std::string>> root_associated_consts;
    // IS1 A2: the method that meets each requirement of a list-form conformance, keyed by
    // (interface, target key, interface type arguments as written-resolved text, requirement);
    // the value keeps the conformance's module so a root recheck can drop its entries. Users:
    // bound-call dispatch (A6), LSP go-to-impl (C3), R4d vtables.
    std::map<std::tuple<const Interface*, std::string, std::string, std::string>,
             std::pair<Function*, const Module*>>
        conformance_methods;
    // IS1 A3 (E0418 across modules): the module declaring each (interface, target key,
    // interface args text) conformance, list or statement; pruned for the root on recheck.
    std::map<std::tuple<const Interface*, std::string, std::string>, const Module*>
        conformance_homes;
    bool executable_build = false;
    bool library_build = false;
    // R6a.7 slice 3: the next resolve_type is the direct pointee of a raw pointer, where a
    // `c opaque` type is allowed (resolve_type consumes it).
    bool opaque_pointee = false;
    // Bounds for untrusted source (see resolve_type): resolve_type frames in progress, and the
    // deepest alias chain referenced by the alias being resolved.
    size_t type_nesting = 0;
    size_t alias_level = 0;
    // Distinct type names spell their whole tree, so doubling aliases (`type B = Result<A, A>`)
    // make short source name exponentially long types. Uses are free (interned, shared); the
    // text of distinct names this check creates (interned_type_name_bytes past
    // type_name_bytes_start) is bounded relative to the program: check() sets 16 bytes per
    // source byte, at least 64 MiB. It bounds amplification, never program size. A root recheck
    // (D243) resets the table first and starts from what the last full check spent
    // (`type_name_bytes_prior` = `type_name_bytes_full`: the imports and the root it replaces),
    // so the spend does not add up over rechecks; every check leaves its total in
    // `type_name_bytes_spent`.
    size_t type_name_bytes_start = 0;
    size_t type_name_bytes_prior = 0;
    size_t type_name_bytes_spent = 0;
    size_t type_name_bytes_full = 0;
    static constexpr size_t minimum_type_name_budget = size_t{1} << 26;
    static constexpr size_t type_name_bytes_per_source_byte = 16;
    size_t type_name_budget = minimum_type_name_budget;
    // R4c c5: bytes of the generic instance names made so far (spent from the same budget).
    size_t instance_name_bytes = 0;
    // Per-use amplification of result tracking: borrow analysis and lowering enumerate every
    // nested result position of a value, and `type B = Result<A, A>` (or a struct holding two
    // fields of the previous level) doubles them per level while storage stays small. One
    // budget of one position per source byte (at least 2^22) is spent by spelled alias uses
    // (their structural positions), spelled type uses (their nominal positions) and every
    // checked value and pattern binding (all positions, spelled or inferred). Uses inside alias
    // targets are not charged (only their final uses are expanded). `root_result_positions`: the
    // part units[0] spent, which a root recheck gives back (D243).
    size_t alias_result_positions = 0;
    size_t root_result_positions = 0;
    size_t std_result_positions = 0;
    size_t alias_targets_resolving = 0;
    // Set only inside resolve_type_reference (editor navigation): type resolution then returns
    // poisoned nominal types instead of throwing Poisoned, so hover / definition still reach
    // them; checking never sees it set.
    bool navigating = false;
    bool strict_capability_promises = false;
    static constexpr size_t minimum_alias_result_budget = size_t{1} << 22;
    size_t alias_result_budget = minimum_alias_result_budget;
    // Result positions per distinct type, by TypeName::memo_key() (the TypeName keeps LongTypeName*
    // alive). Behind a pointer (created on first use), like the maps above, so moving a Program
    // cannot throw.
    std::unique_ptr<std::unordered_map<uint64_t, std::pair<TypeName, size_t>>> result_position_memo;
    // Per distinct parameter-free type, after traits_final (a memo: filled through const Program&).
    mutable std::unique_ptr<std::unordered_map<uint64_t, TypeFacts>> type_facts;
    // deep_interface_hash memo by unit index ("" = not yet computed); filled through
    // const Program&, so call it on one thread (before any worker pool starts).
    mutable std::unique_ptr<std::vector<std::string>> deep_interface_hashes;
    // interface_surface_hash memo by unit index ("" = not yet computed) and the units of each
    // module name; same single-thread rule as deep_interface_hashes.
    struct InterfaceSurfaces {
        std::vector<std::string> hashes;
        // L4.4: 4-facet split hashes (`decl`, `layout`, `borrow_export`, `inline_body`) and
        // per-unit replace bits indexed alongside `hashes`.
        std::vector<SplitSurfaceHash> split_hashes;
        std::vector<uint8_t> replace_bits;
        // P2 b1: fingerprint() of each hashed unit's interface_text and that text's size
        // ("" = not computed), so metadata.json need not format the interfaces again.
        std::vector<std::pair<std::string, size_t>> interface_fingerprints;
        StringUnorderedMap<std::vector<size_t>> units_by_module;
    };
    mutable std::unique_ptr<InterfaceSurfaces> interface_surfaces;
    // L4.4: per-unit consumed facet masks (`consumed_surfaces[importer][imported] -> bitmask`),
    // persisted across `interface_surfaces.reset()` and populated by checker/summary replay.
    mutable std::vector<std::unordered_map<size_t, uint8_t>> consumed_surfaces;
    // L-OWN.8: package-internal inferred receiver-view summary edges verified across modules.
    mutable uint64_t summary_view_edges = 0;
    // L4.3 Part 2: checker-phase concrete generic instance verdict hits and misses, and preloaded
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
    std::unordered_map<std::string, VerifiedInstanceVerdict> verified_instance_verdicts;
    // P2 b4 (src/summary.hpp): the build's module summaries (owned by the driver; null = off)
    // and a count of program-wide effects a body check made (instances, closure environments,
    // result shapes, async frames); a plain body that changes it is never summarized.
    BodySummaries* body_summaries = nullptr;
    uint64_t body_effects = 0;
    // Optional editor output: when set, checking records use-site -> declaration links.
    ResolutionIndex* resolutions = nullptr;
    // Phase 4A: storage of non-root units' const_for/generic_edges/static_assert checks so
    // daemon root-only rechecks and `std.cxmod` hydration still validate user conformances
    // against non-root defaults. When compiling a dependency snapshot, its entry module
    // is also a non-root unit from the consuming project's perspective.
    std::shared_ptr<ProgramBodyChecks> non_root_body_checks;
    // Phase 4A: set when partition() mutates Program via async_instance / remeasure_async_frames
    // (which store pointers into transient Partition::instances), disqualifying WarmProgramCache.
    bool partition_mutated_async = false;
    // Phase 5B: true if any unit's checked body contains a `Stmt::ConstFor`, letting reachability
    // skip whole-AST `contains_const_for` pre-scans on programs without compile-time reflection
    // loops.
    bool has_const_for = false;
    // Phase 8A: true when >= 1 `shipped_std` unit in `program` was hydrated from `std.cxmod`.
    bool has_snapshot_hydrated = false;
    // Phase 8A: set when a non-hydrated unit reuses a hydrated parametric stdlib instance whose
    // parameter traits differ from the requested arguments, triggering a clean full-check fallback.
    bool snapshot_reclaim_failed = false;
    // Phase 8A: transient per-unit fixup data collected while hydrating units from `std.cxmod`
    // during `load_program` (cleared once `hydrate_std_snapshot_program` completes).
    std::shared_ptr<StdSnapshotHydration> snapshot_hydration;
    // Phase 5B: transient O(1) lookup index active only while run_phases() executes (null outside).
    CheckIndex* check_index = nullptr;
};
// RF2.d.5 (F-038, D-C387): a library's C API = the `export C fn`s of the root package (the
// package of units[0]). A dependency package's `export C fn` keeps its C symbol and calling
// convention (C code in the program links to it) but is no DLL / .so export and stays out of
// `--emit-header`, so a dependency's C callbacks cannot leak their types into the header.
inline bool library_export(const Program& program, const Unit& unit, const Function& f) {
    return f.c_abi == Function::CAbi::Export && !f.instance && !unit.shipped_std &&
           (program.units.empty() || unit.package_id == program.units[0]->package_id);
}
// The unit a module-path prefix names from `unit` (checker exact_module, shared with the LSP):
// this module's logical name, an import alias or an import path; null = none. Interface bounds
// and impl interfaces resolve through it only (interfaces are not importable by symbol, E0110).
const Unit* exact_unit(const Program& program, const Unit& unit, const std::string& prefix);
// Natural storage of a checked value type, as lowering lays it out (64-bit targets). Sizes
// saturate just above `storage_limit`, so oversized nested arrays cannot overflow.
StorageLayout storage_layout(const Program& program, const Type& type);
// R9 step 4: lays out an async fn's operation once async_transform gave it the frame's fields.
void measure_async_frame(Program& program, const Structure& op, Source& source);
// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout engine's result for
// every laid-out non-generic struct / c struct / c union of the non-std modules, sorted by
// name: {"records":[{name, kind, size, align, fields:[{name, offset, size, align}]}]}.
std::string layout_report(const Program& program);
// The layout engine's result for one laid-out non-generic record (layout_report's rows; RF2.b1
// header asserts): whole storage + per field offset, own storage and bitfield place.
struct RecordLayout {
    struct FieldLayout {
        uint64_t offset = 0;
        StorageLayout storage;
        uint64_t bit_offset = 0, bit_width = 0;
    };
    StorageLayout whole;
    std::vector<FieldLayout> fields;
};
RecordLayout record_layout(const Program& program, const Structure& structure);
// Whether `type` holds a sized array by value; valid once traits are final.
bool contains_array(const Program& program, const Type& type);
// DF.5: canonical spelling and substitution of parametric array length expressions (`u8[N]`,
// `u64[(BITS + 63) / 64]`), shared between the checker and generic monomorphization.
std::string canonical_length_text(const Expr& expr);
Type rebuild_array_type(Type element, const Type& template_array);
Type substitute_array_length(const Program& program, Type element, const Type& array_type,
                             const std::function<const Type*(std::string_view)>& lookup,
                             Source* source, Span span);
Type substitute_type_params(Program& program, const std::vector<GenericParam>& generics,
                            const std::vector<Type>& args, const Type& t);
const Function* const_callee_of(const Program& program, const Expr& call, bool any = false);
bool const_argument(const Type& t);
Wide const_argument_value(const Type& t);
std::string const_argument_text(Wide value);
// Fills the memos lowering reads through `const Program&` (contains_array's per-nominal-type
// map) for every structure and enumeration, so lowering CGUs on worker threads only reads the
// Program (P1c 13). Call after check(), before lowering starts.
void settle_lowering_memos(const Program& program);
Module parse(Source& source, const std::vector<Token>& tokens, SyntaxLayout* layout = nullptr);
// HX1.4 (L627): makes a counting `a..=b` loop stop at `b` without stepping past it (`b` = the
// type's max overflowed the step). `loop` = `for (; c <= e; c += 1)`; it becomes
// `for (; flag && c <= e; if (c < e) { c += 1; } else { flag = false; })` and the
// `var flag = true;` binding to place before the loop is returned.
S inclusive_range_step(Stmt& loop, const std::function<E(Span)>& counter,
                       const std::function<E(Span)>& end, const std::string& flag, Span head);
// The parser's reserved words (never identifiers), and whether `word` lexes as one identifier
// token that is not reserved (editor rename, D214).
bool reserved_word(std::string_view word);
bool valid_identifier(std::string_view word);
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan = nullptr,
                     const TargetDescription& target = host_target());
// H5.1: as above, conditions evaluated against `build` (profile chain, features) too.
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build);
// P2 b4 slice 2: the `{..}` fn bodies of an imported file the loader may leave unlexed (sorted,
// disjoint byte spans; empty = lex the whole file). src/summary.hpp BodySummaries answers from
// the module summaries.
struct BodySkips {
    // Thread-safe: the loader's prefetch (P2 b3) asks from several worker threads at once.
    virtual std::vector<Span> skips(const Source& source) const = 0;
    // source is about to be destroyed (a prefetched file the import walk never took).
    virtual void forget(const Source& source) const = 0;

  protected:
    ~BodySkips() = default;
};
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const BodySkips* skips, const StdSnapshot* std_snapshot = nullptr,
                     bool decl_only_std = false);
// The tokens of `source` with each span of `skips` (sorted, disjoint, each a `{..}`) replaced by
// one lazy_body_text token; nothing when a span is out of order or bounds or does not end the
// tokens before it exactly (a comment or literal across its start).
inline constexpr std::string_view lazy_body_text = "\x01{..}";
std::optional<std::vector<Token>> lex_skipping(Source& source, const std::vector<Span>& skips);
// Parses `f.lazy_body` into `f.body` (and clears it). False, with `f` and the source's
// diagnostics unchanged, unless the body parses alone, cleanly and portably.
bool parse_lazy_body(Source& source, Function& f);
void select_target(Source& source, Module& module, const BuildConfig& build,
                   std::vector<Span>& inactive_spans);
// The default configuration of `target`: profile `dev`, no features, names unchecked.
void select_target(Source& source, Module& module, const TargetDescription& target,
                   std::vector<Span>& inactive_spans);
void check(Program& program, bool executable);
// Check a standalone dependency for serialization, retaining its entry module's obligations.
void check_package_for_snapshot(Program& program);
// Lints of the entry package's units after a clean check (src/lint.cpp): warnings, each with
// its location; W0920 (D-C219) carries a fix. `only` = just that unit (the editor).
std::vector<Diagnostic> lint(const Program& program, const Source* only = nullptr,
                             bool check_format = false);
// D266: respells the item paths in root's diagnostics from `start` on (messages + notes) the way
// source writes them: `lib.Point` -> `lib::Point`, `p_<id>.a.b.Item.method` ->
// `p_<id>::a::b::Item.method` (user_text then spells the identity), an import alias `d.Value` ->
// `d::Value`, a bare dotted module `a.b` -> `a::b`. Only dotted runs whose prefix is an item (or
// module, or alias) of `program` change; field accesses and file names stay as written.
void spell_item_paths(const Program& program, Source& root, size_t start);
// Editor root recheck (D241). forget_root_checking drops what checking
// units[0] added to the program's shared state (its nominal types, the result shapes only it
// resolved, its result budget share, the memos) and never reads units[0]->source; it can run
// again after an interrupted recheck. Then the caller installs the new root text and module,
// and recheck_root runs every check phase over units[0] only, every other unit staying as
// checked. Valid only while every other unit checked clean and is unchanged (the caller's
// rules, analysis_session.hpp). Same diagnostics contract as check(); `needs_full` is set when
// the result may differ from a full check's (a reclaimed shape, D242).
void forget_root_checking(Program& program);
void recheck_root(Program& program, bool executable, bool& needs_full);
// Phase 7A: Generalized any-module plain-body incremental recheck for WarmProgramCache.
struct DirtyUnitInput {
    size_t unit_index = 0;
    std::string source_text;
    std::optional<FileStatMeta> read_stat;
};
struct UnitBodyRecheckOutcome {
    bool applied = false;               // dirty units' plain bodies checked & committed
    bool syntax_or_check_error = false; // compile error merged into units[0]->source; rolled back
    bool fallback_full = false;         // declaration/interface/side-effect change; rolled back
    bool failed_in_borrow = false;      // true if syntax_or_check_error came from borrow check
    std::vector<size_t> checked_units;
};
UnitBodyRecheckOutcome recheck_non_root_bodies(Program& program,
                                               const std::vector<DirtyUnitInput>& dirty_units,
                                               bool executable, uint64_t& borrow_work,
                                               double* resolve_ms_out = nullptr,
                                               double* borrow_ms_out = nullptr);
// Returns the borrow-check work units spent, summed over function bodies
// (history.md#borrow-stopgap). Adds each checked body's work units to `work` (also a body refused
// over its budget, D100). `root_only` (editor root recheck): borrow-checks units[0] alone, the
// other units' results staying as computed; valid only after a full pass set
// program.borrows_checked. `facts` (borrow_facts.hpp, D260): when set, receives the move / loan
// facts of every body checked; a failing body's facts stop at its error.
struct BorrowFacts;
void check_borrows(Program& program, uint64_t& work, bool root_only = false,
                   BorrowFacts* facts = nullptr);
// Phase 7A: borrow-checks ONLY the specified `units` subset (in `program.order` order), leaving
// all other units' borrow state untouched; valid only while `program.borrows_checked` is true.
void check_borrows_units(Program& program, const std::vector<size_t>& units, uint64_t& work);
// Recheck pending linear obligations in actual frame order, after lifting suspensions.
void check_frame_cancellation(Program& program, Source& source, Function& function);
void refuse_std_only(const Unit& unit);
enum class ThreadMarker { Transfer, Share };
bool thread_marker(const Program& program, const Type& type, ThreadMarker marker);
// R9 step 4 (async_transform.cpp, docs/history.md#async 2.1): after the borrow check, lifts
// every `await` of an `async fn` body into its own `let $awaitN = await op;` statement and lays
// out the operation's frame (Structure::async_slots); lowering then emits the poll state machine.
void async_transform(Program& program, bool root_only = false);
// R9 s5: the same transform on one instance of a generic `async fn` (codegen/instances.cpp
// makes its operation instance + poll), then every concrete frame (and each concrete struct
// holding one by value) re-measured once the instance frames in `extra` have their fields.
void async_transform_instance(Program& program, Source& source, Function& f);
void remeasure_async_frames(Program& program, const std::vector<const Structure*>& extra);
// D115 recheck (AGNI_INTERNAL_RECHECK_INSTANCES=1, codegen/instances.cpp): share the program's
// receiver lookup across substituted bodies. An error absent in the generic becomes E9000.
std::function<void(size_t, Function&)> instance_borrow_checker(Program& program,
                                                               uint64_t* work = nullptr);
// R4c c5 (D473): the concrete struct / enum instance for a parametric shape (`Pair<T, u8>`)
// with its arguments mapped by `substitute` (codegen/instances.cpp); made on first need.
Type substitute_instance_type(Program& program, const Type& parametric,
                              const std::function<Type(const Type&)>& substitute);
// R9 s5: the instance of a generic async fn's operation template `op` for concrete `args`.
Type operation_instance_type(Program& program, const Structure& op, const std::vector<Type>& args);
// R8.1: the result enum for a substituted `T fails E` in a generic instance (made on demand).
Type instance_result_shape(Program& program, size_t unit, const Type& result);
// H4.2: E0860 text when `type` is an Atomic<T> instance with no lock-free T, else empty (the
// clone pass checks instances made by substitution, which have no use site).
std::string atomic_instance_lock_free(const Program& program, const Type& type);
std::string byte_cast_instance_error(const Program& program, const std::string& name,
                                     const Type& from, const Type& to);
// R4c c5 slice 2 (D475): `T.Name` inside a generic fn is an opaque projection leaf
// (Type::Parameter named "T.Name"); `projection_parts` splits one into (T, Name) (nullopt for a
// plain parameter). `project_associated` maps it for T bound to `argument`: the impl's
// associated type for a concrete argument, a projection of a parameter argument (a generic body
// calling another), else the projection unchanged (the bound check reports).
// DF.3b (D124): a projection of a `ref type` carries an opaque loan set (like `<ref T>`).
// RF2.d.7 (F-049): `copies` = the associated type is bounded `Copy` / `Plain` (copyable leaf).
Type projection_type(const Type& parameter, const std::string& name, bool borrows = false,
                     bool copies = false, bool plain = false, bool share = false,
                     bool transfer = false, bool reload_safe = false);
// RF2.d.7 (F-049): whether associated type `a` is written `type Name: Copy` / `Plain` (markers
// are builtin names, so this needs no resolved bound).
bool associated_copies(const AssociatedType& a);
std::optional<std::pair<std::string, std::string>> projection_parts(const Type& t);
Type project_associated(const Program& program, const GenericParam& parameter, const Type& argument,
                        const Type& projection);
// R4-2 (D1014): E0414 text when `projected` (= `argument`'s associated type `name` through a
// bound of `parameter`) misses that associated type's interface bound; empty when met or still
// generic. The clone pass checks definitions whose bound was undecidable (`type Box.Dev = T;`).
std::string associated_bound_miss(const Program& program, const GenericParam& parameter,
                                  const Type& argument, const std::string& name,
                                  const Type& projected);
// Test only (history.md#borrow-sparse sp6j, D424; the fuzz differential): this thread's borrow
// checks run the dense oracle (true) or the sparse engine (false) whatever
// AGNI_INTERNAL_BORROW_DENSE says; nullopt = the environment's choice again.
void set_borrow_engine_for_testing(std::optional<bool> dense);
struct LoweringOptions {
    bool trace_resources = false;
    // Fault injection: lowering emits one mistyped store, which the IR builder must reject.
    bool type_fault = false;
    // Fault injection: an integer constant is produced at i64 whatever its type, which the
    // producer check in expression() must reject.
    bool width_fault = false;
    // Fault injection: lowering adds `@crux.fault` with an unterminated entry block, which the
    // LLVM verifier must reject (AGNI_INTERNAL_IR_FAULT=ir-verify).
    bool verify_fault = false;
    // Fault injection: lowering adds `@crux.fault.fatal`, which calls the AArch64-only
    // `llvm.aarch64.irg`: the verifier accepts it, x86 instruction selection reports a fatal
    // error ("Cannot select"; AGNI_INTERNAL_IR_FAULT=llvm-fatal, D24). Set by the driver for the
    // one CGU the fault goes to (the entry CGU, or AGNI_INTERNAL_IR_FAULT_CGU's index).
    bool fatal_fault = false;
    // H1.1 (history.md#debug-sanitizers step 1): `--debug=lines|full` builds line tables + scopes
    // (full adds types + variables at H1.2); none = no debug call at all, IR byte-identical.
    enum class Debug { None, Lines, Full } debug = Debug::None;
    // `--remap-path-prefix=<from>=<to>`, in command order: the last matching prefix of a source
    // path is replaced in debug info and in panic source paths (GCC / Clang, D294).
    std::vector<std::pair<std::string, std::string>> remap = {};
    // H1.5 (D81): `--sanitize=address`: `sanitize_address` on every defined Agni function (the
    // emit pipeline adds the `asan` pass). Off = no call at all, IR byte-identical.
    bool address_sanitizer = false;
    // R8.2 (D-R8.11): `--sanitize=thread`: `sanitize_thread` on every defined Agni function (the
    // emit pipeline adds `tsan-module` + `tsan`). Off = no call at all, IR byte-identical.
    bool thread_sanitizer = false;
    // H1.5 slice 5d (D83): link name of the `fn(data: Slice<u8>)` fuzz target; set, the entry CGU
    // defines `LLVMFuzzerTestOneInput` calling it instead of `main` (libFuzzer brings its own).
    std::string fuzz_target = {};
    // H2.4a (D581): `--unsafe-checks=on|off` (default on at O0, off at O2): P0008 checks before
    // raw pointer accesses (alignment) and pointer makers (zero address). Off = no IR at all.
    bool unsafe_checks = false;
    // L3 (D639): `agni build <source> --test`: `test` declarations are lowered and the entry CGU's
    // `main` runs them through the runtime's crux_test_main (the root module's own `main` is not
    // the entry). Off = tests are not lowered, IR byte-identical.
    bool test = false;
    // VG (G1b): `agni build <source> --bench`: `bench` declarations are lowered and `main` runs
    // `crux_bench_main`.
    bool bench = false;
    // RF2.a1 (history.md#library-output, D-C380): `--lib shared` on Windows: every `export C fn`
    // gets the `dllexport` storage class (lld-link builds the DLL export table + import library).
    // Off = IR byte-identical.
    bool dll_export = false;
    // RF2.b2 debt (h7-rest): `--emit-header`: the entry CGU defines this exported one-byte
    // constant (c_header's ABI symbol), which the header references. Empty = IR byte-identical.
    std::string abi_symbol;
};
// `path` with the last `remap` prefix that matches on a component boundary replaced (or
// unchanged). Windows: `/` and `\` equal, ASCII case-insensitive.
std::string remap_path(const std::string& path,
                       const std::vector<std::pair<std::string, std::string>>& remap);
struct Partition;
// The textual IR of CGU `cgu` of `partition` (codegen/cgu.hpp): what --emit-llvm writes as
// `ir/<cgu>.ll` and the sink check compares with the module LLVM built.
std::string llvm_ir(const Program& program, const Partition& partition, size_t cgu,
                    const LoweringOptions& options = {});
// Internal fault injection (src/ir_failure.cpp): AGNI_INTERNAL_IR_FAULT makes code generation
// fail on purpose, so every internal-error path is testable in every build type. ir-text
// appends a parse error to the text LLVM parses (inject_ir_fault); ir-verify makes lowering add a
// function the IR verifier rejects (LoweringOptions::verify_fault); ir-type makes lowering emit
// a mistyped instruction (type_fault), ir-width a producer return a value of the wrong width
// (width_fault); llvm-fatal makes LLVM report a fatal error (fatal_fault), llvm-crash makes the
// driver fault inside the crash guard (raise_crash_for_test, crash.hpp), llvm-abort makes it call
// abort() there (abort_for_test); llvm-fatal-refault is llvm-fatal whose report then faults
// (CrashEnvelope::refault_for_test). Any other value (or none) injects nothing.
enum class IrFault {
    None,
    Text,
    Verify,
    Type,
    Width,
    SinkMismatch,
    LlvmFatal,
    LlvmFatalRefault,
    LlvmCrash,
    LlvmAbort
};
IrFault ir_fault(const std::optional<std::string>& value);
// llvm-fatal or llvm-fatal-refault: LLVM reports a fatal error.
inline bool llvm_fatal_fault(IrFault fault) {
    return fault == IrFault::LlvmFatal || fault == IrFault::LlvmFatalRefault;
}
void inject_ir_fault(std::string& ir, IrFault fault);
// `sink-mismatch`: makes the TextSink text the sink check compares differ from the LlvmSink
// module, so the check's fail path can be tested. The written IR is untouched.
void inject_sink_fault(std::string& checked_text, IrFault fault);
// Rejected-IR report (src/ir_failure.cpp). The first error line of `diagnostics`, the staged module
// path replaced by `dump_name`, bytes outside printable ASCII replaced by '?', capped at `limit`
// bytes.
std::string ir_error_excerpt(const std::string& diagnostics, const std::string& staged,
                             const std::string& dump_name, size_t limit = 512);
// The rejected module is kept whole as one fixed file per cache slot: a rename of the staged
// module (no copy, so its size costs nothing), replacing the slot's previous dump.
std::filesystem::path failed_ir_path(const std::filesystem::path& slot);
void save_failed_ir(const std::filesystem::path& staged, const std::filesystem::path& dump);
std::string interface_text(const Module& module);
// GE.2: resolve and validate a written field-scoped receiver view (`self: &mut T.{...}`).
void resolve_receiver_view(Source& source, const Program& program, Function& f);
// GE.2: format a canonical `.{...}` receiver view suffix for diagnostics, hover, and code actions.
std::string format_receiver_view(const Program& program, const Function& f,
                                 const ReceiverView& view);
// D787: the body expression lowering may inline at a call of `f` (a projection: one `return E;`
// whose E only reads parameters, fields, view lengths / data pointers and pointer casts; no
// call, check, cleanup or generics), else nullptr. Valid after check(). interface_text prints
// a public one (projection_text), so a body edit rekeys importers.
const Expr* inline_projection(const Function& f);
std::string projection_text(const Function& f, const Expr& body);
// The unit's public interface folded with those of everything it imports, transitively (P1c 14a):
// BLAKE3("crux-deep-16\n" + <interface_text byte count> + "\n" + interface_text + the deep hash
// of each distinct direct import, in deep_import_order), 64 hex digits. Equal deep hashes = the
// unit's own interface and every interface it can observe are unchanged, so dependents need no
// rebuild. Independent of unit indices (adding an unrelated module shifts them, not the hash).
// Valid after check(); memoized in program.deep_interface_hashes (not thread-safe). An import
// cycle (load_program rejects them first) throws std::logic_error.
const std::string& deep_interface_hash(const Program& program, size_t unit);
// P2 b5 early cutoff (D-P2.3): the part of the program a direct importer of `unit` can observe
// through it. BLAKE3("crux-iface-5\n" + <text byte count> + "\n" + text) + the sorted surface
// hashes of every unit the text names, 64 hex digits; text = interface_text + "reexports\n" +
// the `pub import` identities. A unit is named when a `module.Item` spelling in interface_text
// has its module name as a dot prefix or its first segment is one of the unit's import aliases
// (module or symbol), and every `pub import` names its defining unit by index (structural, not
// spelled); only already-hashed units count, and the walk
// hashes every import (deep_import_order) first, so each named import ancestor is folded. A
// unit with a `const fn` folds all its direct imports (bodies run for importers). Unlike the deep
// hash, an import the interface never names stays out: an implementation-only dependency's
// edit stops at its direct importers. Memoized in program.interface_surfaces (not thread-safe);
// an import cycle throws std::logic_error.
const std::string& interface_surface_hash(const Program& program, size_t unit);
// L4.4: per-unit split surface hashes, replace bits, stable unit surface key, and consumed mask
// recording.
SplitSurfaceHash unit_split_surface_hash(const Program& program, size_t unit);
bool unit_has_replace_bit(const Program& program, size_t unit);
Digest unit_surface_key(const Program& program, size_t unit);
void record_consumed_surface(const Program& program, size_t importer, size_t imported,
                             uint8_t mask);
void collect_consumed_surfaces(const Program& program);
// Phase 5B: fills program.interface_surfaces for all units in parallel across `workers` threads
// before concurrent unit_input_digest calls read it. Exact match with serial
// interface_surface_hash.
void precompute_interface_surfaces(const Program& program, size_t workers);
// The unit's distinct direct imports (unit indices) in a stable order: module name, then package
// id, then source path, never unit index. Build-cache keys fold import deep hashes in this order.
std::vector<size_t> deep_import_order(const Program& program, size_t unit);
// What the unit's symbol imports resolve to, one line each: alias, kind, defining package id +
// module + item name (through `pub import` chains, R5.3d). `reexported_only` keeps the `pub
// import` bindings (the unit's interface); false keeps all (the importer's own cache key).
std::string imported_symbol_identities(const Program& program, size_t unit, bool reexported_only);

// Editor analysis support. Open documents shadow disk files during module loading.
struct SourceProvider {
    SourceProvider() = default;
    SourceProvider(const SourceProvider&) = delete;
    SourceProvider& operator=(const SourceProvider&) = delete;
    virtual ~SourceProvider() = default;
    // Returns the overlay text for a path, or null when the path is read from disk.
    virtual const std::string* text(const std::filesystem::path& path) const = 0;
};
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const TargetDescription& target,
                     const SourceProvider& sources);
Program load_program(Source& entry, Module module, const std::filesystem::path& root,
                     const SourcePlan* source_plan, const BuildConfig& build,
                     const SourceProvider& sources);
// Editor workspace loads (history.md#editor-tooling-r3 R3c.3, D245): load_program that keeps the
// program whatever failed. Each failed import leaves only its diagnostic (D201) and the modules
// that did load stay, so one broken module never empties a workspace index.
Program load_program_partial(Source& entry, Module module, const std::filesystem::path& root,
                             const SourcePlan* source_plan, const TargetDescription& target,
                             const SourceProvider& sources);
Program load_program_partial(Source& entry, Module module, const std::filesystem::path& root,
                             const SourcePlan* source_plan, const BuildConfig& build,
                             const SourceProvider& sources);
struct SymbolReference {
    enum Kind {
        Local,
        Function,
        Method,
        Structure,
        Field,
        Enumeration,
        Variant,
        Constant,
        Module,
        Alias
    } kind = Local;
    std::string file;           // source path containing the identifier
    Span span;                  // identifier bytes at the use or declaration
    std::string target;         // defining source path
    Span declaration;           // defining identifier bytes
    std::string detail;         // rendered declaration for hover
    std::string deref_note;     // implicit Deref/DerefMut chain for hover
    bool public_symbol = false; // declared `pub` (semantic tokens' `public` modifier)
};
// Completion probe (D207): the editor re-analyzes its text with
// `probe_identifier` at the cursor; the first lookup of that name that fails in the root unit
// records what the checker knew there. Recording never changes checking.
inline constexpr std::string_view probe_identifier = "__crux_probe";
struct CompletionProbe {
    enum Kind {
        None,
        Scope,            // a plain name: locals, then the root unit's items, imports, keywords
        Member,           // `value.probe` or `value.probe()`: fields + receiver methods of `type`
        TypeMember,       // `Struct.probe`: methods of the structure `type`
        Module,           // `m::probe`: items of `module` (pub only when foreign)
        Variant,          // `Enum.probe`, `.probe` with an expected enum, match arms: `type`
        InitializerField, // `S { probe: ... }`: fields of the structure `type` not yet `given`
        Type,             // a type position; `module` set when module-qualified (`m::probe`)
    } kind = None;
    std::string type;   // structures / enumerations key ("module.Name") or the shown type
    std::string module; // Module / Type: the module whose items complete
    bool array = false; // Member on an array or slice: the builtin len() / slice()
    struct Local {
        std::string name, detail; // detail: `let x: T` / `var x: T`
    };
    std::vector<Local> locals;      // Scope: innermost first, shadowed names dropped
    std::vector<std::string> given; // InitializerField: fields already written
};
struct ResolutionIndex {
    std::vector<SymbolReference> references;
    bool probing = false; // set by the editor before checking a probe text
    CompletionProbe probe;
    // Body-scoped probe recheck (history.md#editor-r3d R3d.1, D259 / D270): set -> the root unit
    // checks only the function body containing this byte offset; its other bodies are skipped (a
    // probe reads none of their results). `probe_bodies_skipped` counts them.
    std::optional<size_t> probe_focus;
    size_t probe_bodies_skipped = 0;
};
std::string display_type(const Type& type);
// H9.2b (D-C69), L-7 slice 2 (checker.cpp): true when `t` can be a `std::dylib` symbol table (a
// `reflect c struct` of pub pointer-word fields), else false with the E0872 reason in `why`.
bool symbol_table_shape(const Program& program, const Type& t, std::string& why);
// L-7 slice 1 (checker.cpp): the std::reflect descriptor text of `reflect struct` `t`, else
// nullopt with the E0102 reason in `why`; reflect_kind = `t`'s FieldKind code.
std::optional<std::string> reflect_descriptor(const Program& program, const Type& t,
                                              std::string& why);
uint32_t reflect_kind(const Program& program, const Type& t);
// VG (G11): deterministic 128-bit BLAKE3 TypeId (hi, lo) and human type name of `t`.
std::pair<uint64_t, uint64_t> reflect_type_id(const Type& t);
std::pair<uint64_t, uint64_t> reflect_layout_id(const Program& program, const Type& t);
std::string reflect_type_name(const Type& t);
// DF.4a (E0208): how to end a value of `type`, which holds a linear value: names the first
// linear type inside it and its consumers (`; consume it by moving it, or with L.finish`).
std::string linear_consume_hint(const Program& program, const Type& type);
std::string display_function(const Function& function);
// c7 slice 5 (D737): the Program::conformance_homes / conformance_methods args text of interface
// `interface` for `self`: the written args, then each omitted one's default (`Self` = self).
std::string bound_arguments_text(const Interface& interface, const std::vector<Type>& written,
                                 const Type& self);
// Identifier spans of a '::'/'.'-joined path starting at `start` (a leading '.' is skipped).
std::vector<Span> path_spans(const std::string& text, size_t start, size_t end);
// Identifier path following `keyword` inside `within`, skipping comments and text literals.
std::vector<Span> keyword_path(const std::string& text, Span within, const std::string& keyword);
// Path of the file's module declaration: only when `module` is the first token, else empty.
std::vector<Span> module_declaration_path(const std::string& text);
// First identifier token equal to `name` inside `within`; empty span when absent.
Span identifier_span(const std::string& text, Span within, const std::string& name);
// Identifier immediately preceding `before`, separated by optional trivia and `separator`.
Span identifier_before(const std::string& text, size_t before, char separator);
// Identifier following `after`, separated by optional trivia and a '.' member access.
Span member_after(const std::string& text, size_t after);
// Declaration descriptions: `target`, `declaration` and `detail` are filled; the use site is not.
SymbolReference describe(const Unit& owner, const Function& function);
SymbolReference describe(const Unit& owner, const Structure& structure);
SymbolReference describe(const Unit& owner, const Structure& structure, const Field& field);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration, size_t variant);
SymbolReference describe(const Unit& owner, const Constant& constant);
// `type Name = target;`: hover shows the spelling as written and, when it differs, the resolved
// type.
SymbolReference describe(const Unit& owner, const TypeAlias& alias);
SymbolReference describe_module(const Unit& owner);
// Records every declaration of one checked unit (names, fields, variants, parameters).
void index_declarations(const Program& program, size_t unit, ResolutionIndex& index);
// Resolves a type path exactly as the checker would inside `unit`; no diagnostics remain.
std::optional<SymbolReference> resolve_type_reference(Program& program, size_t unit,
                                                      const std::string& name);
// UA.2 / UA.5 (checker.cpp -> instances.cpp): shared meta reflection queries and constant cloning.
bool is_meta_record(const Program& program, const Type& type);
bool is_meta_enum(const Program& program, const Type& type);
std::string const_for_bound_miss(const Program& program, const GenericParam& param,
                                 const Type& field_type);
uint64_t meta_field_offset(const Program& program, const Type& type, size_t field_index);
struct MetaMethodEntry {
    const Function* fn = nullptr;
    size_t unit_index = 0;
    std::string short_name;
};
std::vector<MetaMethodEntry> meta_collect_methods(const Program& program,
                                                  const Structure& structure,
                                                  const std::string& site_module);
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module);
bool meta_has_hidden(const Program& program, const Type& type, const std::string& site_module);
// UA2: the `link_name` of a block `static_assert` the checker deferred to its instances (an
// Expr::Boolean keeping args = {condition, message}); the instantiator folds it per instance.
inline constexpr std::string_view deferred_static_assert_mark = "crux.deferred_static_assert";
E clone_constant_expr(const Expr& e, Span span);
} // namespace crux
