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
#include "model/body_checks.h"
#include "model/borrow_traits.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/deferred_checks.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/link_name.h"
#include "model/module.h"
#include "model/program.h"
#include "model/return_move.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/surface_hash.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "modules/body_skips.h"
#include "modules/source_plan.h"
#include "modules/source_provider.h"
#include "platform/file_stat.h"
#include "protocol/json_string.h"
#include "source/input_probe.h"
#include "source/package_spelling.h"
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
