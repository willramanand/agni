#ifndef AGNI_SRC_SEMA_CHECKER_INTERNAL_HPP_
#define AGNI_SRC_SEMA_CHECKER_INTERNAL_HPP_

#include <expected>
#include "model/summary_stale.h"
#include "analysis/PassReport.hpp"
#include "analysis/recheck.h"
#include "analysis/resolution.h"
#include "analysis/resolution_index.h"
#include "model/wide_decimal.h"
#include "syntax/annotations.h"
#include "arch_intrinsics.hpp"
#include "async_checks.hpp"
#include "base/depth_limits.h"
#include "base/digest.h"
#include "base/interner.h"
#include "base/origin_work.h"
#include "base/string_hash.h"
#include "sema/body/dispatch.h"
#include "sema/body/merge.h"
#include "sema/body/result.h"
#include "sema/body/task_plan.h"
#include "capability_graph.hpp"
#include "base/concurrency/worker_limits.h"
#include "const_eval.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/diagnostic.h"
#include "diagnostics/item_paths.h"
#include "diagnostics/recovery.h"
#include "diagnostics/stop.h"
#include "ir/checked_shape.h"
#include "ir/type_storage.h"
#include "language/builtin_roles.h"
#include "language/capabilities.h"
#include "language/lang_items.h"
#include "ir/record_layout.h"
#include "ir/reflection.h"
#include "ir/type_shape.h"
#include "sema/gpu_layout.h"
#include "memory_ops.hpp"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/body_checks.h"
#include "model/borrow_traits.h"
#include "model/clone.h"
#include "model/declarations.h"
#include "model/deferred_checks.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/interface.h"
#include "model/link_name.h"
#include "model/module.h"
#include "model/program.h"
#include "model/qualified_member.h"
#include "model/return_move.h"
#include "model/storage_layout.h"
#include "model/store_plan.h"
#include "model/traits.h"
#include "model/type.h"
#include "model/type_encoding.h"
#include "model/type_facts.h"
#include "model/type_name.h"
#include "model/unit.h"
#include "model/wide_constant.h"
#include "owned_string.hpp"
#include "diagnostics/semantic_options.h"
#include "source/source_origin.h"
#include "sema/associated_types.h"
#include "sema/body/closure_rewrite.h"
#include "sema/body/closure_scan.h"
#include "sema/body/editor_links.h"
#include "sema/body/declaration_owner.h"
#include "sema/body/completion.h"
#include "sema/body/symbols.h"
#include "sema/body/destructure.h"
#include "sema/body/linear_use.h"
#include "sema/body/references.h"
#include "sema/body/local_types.h"
#include "sema/body/match_intervals.h"
#include "sema/body/pattern_values.h"
#include "sema/body/closure_scope.h"
#include "sema/body/function_context.h"
#include "sema/body/binding_scopes.h"
#include "sema/body/exhaustiveness.h"
#include "sema/body/closure_borrows.h"
#include "sema/body/closure_context.h"
#include "sema/body/borrowed_results.h"
#include "sema/body/AsyncOperations.hpp"
#include "sema/body/instance_request.h"
#include "sema/body/integer_folding.h"
#include "sema/body/intrinsic_methods.h"
#include "sema/body/materialize.h"
#include "sema/body/numeric_literals.h"
#include "sema/body/run_stats.h"
#include "sema/body/schedule.h"
#include "sema/body/wave_diagnostics.h"
#include "sema/body/worker_context.h"
#include "sema/body/worker_outcome.h"
#include "sema/check_program.h"
#include "sema/conformance/Registration.hpp"
#include "sema/conformance/AssociatedChecks.hpp"
#include "sema/conformance/DefaultMethods.hpp"
#include "sema/conformance/Requirements.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/context.h"
#include "sema/declaration_index.h"
#include "sema/effects/capture.h"
#include "sema/effects/record.h"
#include "sema/effects/replay.h"
#include "sema/generics/owner.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/instance_bounds.h"
#include "sema/generics/settle_instances.h"
#include "sema/generics/parameters.h"
#include "sema/generics/const_arguments.h"
#include "sema/generics/const_evaluation.h"
#include "sema/generics/bindings.h"
#include "sema/generics/StorePlan.hpp"
#include "sema/generics/bounds.h"
#include "sema/generics/self_types.h"
#include "sema/generics/callable_bounds.h"
#include "sema/generics/interface_bounds.h"
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/marker_bounds.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/structural_bounds.h"
#include "sema/generics/type_parameters.h"
#include "sema/imported_symbols.h"
#include "sema/incremental/CheckDirtyBodies.hpp"
#include "sema/incremental/stage_bodies.h"
#include "sema/instance_types.h"
#include "sema/linear.h"
#include "sema/member_lookup.h"
#include "sema/lookup_diagnostics.h"
#include "sema/visibility.h"
#include "sema/name_lookup.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/c_symbols.h"
#include "sema/passes/annotation_declarations.h"
#include "sema/passes/body_signatures.h"
#include "sema/passes/declare.h"
#include "sema/passes/SignatureBounds.hpp"
#include "sema/passes/DistinctTypes.hpp"
#include "sema/passes/DeferredAssertions.hpp"
#include "sema/passes/TraitValidation.hpp"
#include "sema/passes/GlobalSignatures.hpp"
#include "sema/passes/FunctionSignatures.hpp"
#include "sema/passes/InterfaceSignatures.hpp"
#include "sema/passes/NominalSignatures.hpp"
#include "sema/passes/LayoutDirectives.hpp"
#include "sema/passes/TemplateSignatures.hpp"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/error_wraps.h"
#include "sema/passes/layouts.h"
#include "sema/passes/marker_declarations.h"
#include "sema/passes/prepare.h"
#include "sema/passes/signatures.h"
#include "sema/passes/units.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "sema/types/aliases.h"
#include "sema/types/simd.h"
#include "sema/types/template_resolution.h"
#include "sema/types/length_folding.h"
#include "sema/types/FrameLayout.hpp"
#include "sema/types/layout_queries.h"
#include "sema/types/language_types.h"
#include "sema/types/resolve_alias.h"
#include "sema/types/type_limits.h"
#include "sema/types/enum_backing.h"
#include "sema/types/array_storage.h"
#include "sema/types/c_representation.h"
#include "sema/types/construction.h"
#include "sema/types/facts.h"
#include "sema/types/nominal_layout.h"
#include "sema/types/resolve.h"
#include "sema/types/result_positions.h"
#include "sema/types/void_result.h"
#include "sema/surface/dependencies.h"
#include "source/package_spelling.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "support/stage_timer.h"
#include "model/body_summaries.h"
#include "syntax/identifier.h"
#include "syntax/parser.h"
#include "syntax/path_spans.h"
#include "syntax/selection.h"
#include "target.hpp"
#include "value_requirements.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>


namespace crux {

struct ExpectedType {
    const Type* ptr = nullptr;
    constexpr ExpectedType() noexcept : ptr(nullptr) {}
    constexpr ExpectedType(std::nullopt_t) noexcept : ptr(nullptr) {}
    constexpr ExpectedType(const Type* p) noexcept : ptr(p) {}
    constexpr ExpectedType(const Type& t) noexcept : ptr(&t) {}
    ExpectedType(const std::optional<Type>& o) noexcept : ptr(o ? &*o : nullptr) {}
    ExpectedType(const OptionalType& o) noexcept : ptr(o ? &*o : nullptr) {}
    constexpr explicit operator bool() const noexcept {
        return ptr != nullptr;
    }
    constexpr bool has_value() const noexcept {
        return ptr != nullptr;
    }
    constexpr const Type& operator*() const noexcept {
        return *ptr;
    }
    constexpr const Type* operator->() const noexcept {
        return ptr;
    }
    Type value_or(const Type& fallback) const noexcept {
        return ptr ? *ptr : fallback;
    }
    operator std::optional<Type>() const {
        return ptr ? std::optional<Type>(*ptr) : std::nullopt;
    }
};

// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void record_body_effect(Program& program, SummaryEffect effect);
// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
uint64_t registry_effect_mark(const Program& program);
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
bool through_shared(const Expr& e);
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
Type embed_bytes_type();
// L4: the type of `@build::embed_dir(...)`: `Slice<(StringView, Slice<u8>)>`.
Type embed_dir_type(Program& program, Unit& unit, Span span);

class Checker : private FunctionContext {

    const SemanticOptions options_;
    uint64_t* bodies_checked_;
    Source& s;
    Module& module;
    Unit& unit;
    Program& program;
    // Expression diagnostics and local hover text can refer to inferred closure
    // and operation types even when no generic bound is involved. Keep that
    // context here; reflection and annotation values use the plain spelling.
    std::string display_type(const Type& type) const;
    std::string display(const Type& type) const;
    StringUnorderedMap<Function*> functions;
    std::unordered_set<std::string> checked_closures;
    std::vector<Module*> cached_reexport_homes_;
    bool cached_reexport_homes_ready_ = false;
    const std::vector<Module*>& reexport_homes();
    // D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
    bool foreign_package_only(const Function& f, const Module& home) const;

    // D1105: a method found in `home` through a module import counts that import as used
    // (W0922), though the source may never spell its name.
    void note_import_use(const Module* home);
    BodySymbols symbols_{program, unit, s, scopes};
    EditorLinks links_{program, unit, s, scopes, symbols_};
    int if_form_locals = 0; // D1121: `$ifN` locals of `return if ..;` statement forms

  public:
    enum class BailKind : uint8_t { kNone, kStop, kPoisoned, kDeferred, kCancelled };

  protected:
    BailKind bail_ = BailKind::kNone;

  public:
    bool aborted() const noexcept { return bail_ != BailKind::kNone; }
    BailKind bail_kind() const noexcept { return bail_; }
    void clear_bail() noexcept { bail_ = BailKind::kNone; }
    void record_stop(Source& source, Diagnostic diagnostic) {
        RecordFailure(source, std::move(diagnostic));
        bail_ = BailKind::kStop;
    }
    void fail_nonthrowing(Source& source, std::string code, std::string msg, Span span) {
        Diagnostic diagnostic{std::move(code), std::move(msg), span, source.locate(span)};
        record_stop(source, std::move(diagnostic));
    }
    void record_poisoned() noexcept { bail_ = BailKind::kPoisoned; }
    void record_deferred() noexcept { bail_ = BailKind::kDeferred; }
    void record_cancelled() noexcept { bail_ = BailKind::kCancelled; }

    // Mirrors recover(source, body)'s error_limit(), E0002, last_failure(), and Poisoned
    // absorption semantics without throwing. A propagating stop (bare, foreign source, E0002),
    // deferred task, or cancellation leaves bail_ set for callers to check aborted().
    template <typename Body>
    bool recover_nonthrowing(Source& source, Body&& body) {
        PollCancellation();
        const auto before = last_failure().count;
        const BailKind saved = bail_;
        bail_ = BailKind::kNone;
#if defined(__cpp_exceptions)
        // Wave R6e: remove catch once inner sema stops throwing
        try {
            body();
        } catch (const Poisoned&) {
            bail_ = BailKind::kPoisoned;
        } catch (const Stop&) {
            bail_ = BailKind::kStop;
        }
#else
        body();
#endif
        if (bail_ == BailKind::kNone) {
            bail_ = saved;
            return true;
        }
        if (bail_ == BailKind::kPoisoned) {
            bail_ = BailKind::kNone;
            return false;
        }
        if (bail_ == BailKind::kStop) {
            const auto mark = last_failure();
            if (mark.count == before || mark.source != &source ||
                source.diagnostics.empty() ||
                source.diagnostics.back().code == "E0002") {
                return false;
            }
            if (const size_t limit = error_limit();
                limit != 0 && source.diagnostics.size() >= limit) {
                fail_nonthrowing(source, "E0002", error_limit_note(limit),
                                 source.diagnostics.back().span);
                return false;
            }
            bail_ = BailKind::kNone;
            return false;
        }
        return false;
    }

    BodySymbols& Symbols();

  private:
    // UA.2 / UA.5 / M3: active `const for` handles (`std::meta::{Field,Variant,Method}`).
    enum class ConstForHandle : uint8_t { StructField, Variant, VariantField, Method };
    std::unordered_map<int, ConstForHandle> const_for_symbols;
    std::unordered_map<int, Type> const_for_variant_enums;
    std::unordered_map<int, Type> const_for_method_targets;
    bool user_annotations_checked = false;
    bool allow_index_widening = false;

  public:
    using ConstForReq = ProgramConstForReq;
    // UA2: a block `static_assert` in a generic / default body whose condition asks
    // `meta::has_hidden` about a type parameter; it holds per instance, so it is checked where the
    // body meets concrete types (a conformance using the default body, a concrete call).
    using StaticAssertReq = ProgramStaticAssertReq;
    using GenericCallEdge = ProgramGenericCallEdge;

  private:
    std::vector<ConstForReq> fn_const_for_reqs;
    std::vector<StaticAssertReq> fn_static_assert_reqs;
    std::vector<ConcreteGenericCall> concrete_generic_calls;
    std::vector<GenericCallEdge> generic_call_edges;

  public:
    void replay_concrete_generic_call(const Function* fn, std::vector<Type> args, Unit* use_unit,
                                      Span call_span);
    const std::vector<std::pair<const Function*, std::string>>& default_self_hits() const;

  private:
    std::vector<VoidCall> void_calls;
    ValueRequirements value_requirements;
    std::unordered_set<std::string> default_self_eq_params;
    std::vector<std::pair<const Function*, std::string>> default_self_equated_hits;
    static std::unordered_set<std::string> default_interface_self_params(const Unit& u,
                                                                         const Function& fn);
    static bool default_self_types_match(const Type& a, const Type& b,
                                         const std::unordered_set<std::string>& self_eq_params,
                                         std::vector<std::string>* matched_params = nullptr);
    bool match_default_self_types(const Type& a, const Type& b);
    bool is_self_record_ok(const Type& t);
    bool is_self_enum_ok(const Type& t);
    // The `extern C let / var` binding id at the root of place `e`, or -1.
    int foreign_root(const Expr& e) const;
    // The per-expression state a Stop can leave behind mid-expression, restored on scope exit
    // (a balanced expression already restored it, so restoring again is a no-op).
    class Unwind {
        Checker& checker;
        size_t depth, loops;
        bool constant, unsized;

      public:
        explicit Unwind(Checker& owner)
            : checker(owner), depth(owner.scopes.Size()), loops(owner.loop_breaks.size()),
              constant(owner.constant_initializer), unsized(owner.allow_unsized) {}
        Unwind(const Unwind&) = delete;
        Unwind& operator=(const Unwind&) = delete;
        ~Unwind() {
            // pop_back, not resize: shrinking never allocates, and a destructor must not throw.
            while (checker.scopes.Size() > depth) {
                checker.scopes.Pop();
            }
            while (checker.loop_breaks.size() > loops) {
                checker.loop_breaks.pop_back();
            }
            checker.constant_initializer = constant;
            checker.allow_unsized = unsized;
            checker.clear_hint_cache();
        }
    };
    // L10.6b: symbols bound by `async let` (mapped to their poll link_name).
    std::unordered_map<int, InternedString> async_let_polls;
    // H7.4: E0802 for a `@codegen::target_feature` name the target's table lacks.
    void target_feature_declaration(const Function& f);
    // H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
    // enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
    std::vector<std::string> enabled_target_features() const;
    // H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
    // only because its body is checked right here at the literal (not when called), inside the
    // same guards, so the set it records is the one the body was checked under.
    void inherit_target_features(Function& closure) const;
    void target_feature_use(const Function& f, Span span, std::string_view use);
    // H7.5: the E0851 rule for `features` (a fn's own list or a vendor intrinsic's tag).
    void target_feature_need(const std::vector<std::string>& features, const std::string& callee,
                             Span span, std::string_view use);
    // H7.4: the literal names a has_feature `&&` chain proves (empty when it is no such chain).
    static void feature_guard_names(const Expr& e, std::vector<std::string>& names);
    // H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
    // `a || b` false makes both false (their names joined). Anything else proves nothing.
    static void feature_exit_names(const Expr& e, std::vector<std::string>& names);
    // H7.5 (spec 15 SIMD rule 9, D-H7.7): `x86_64::_mm_add_ps(a, b)`, a row of the generated
    // vendor table (arch_intrinsics.hpp) named through `std::arch::x86_64`, which declares only
    // the vendor vector types. Feature tags follow the E0851 rule; pointer parameters need
    // `unsafe` (E0830). Lowering replays the row's clang IR (lowering/arch.cpp).
    struct VendorRow {
        const Module& owner;
        const ArchIntrinsic& row;
    };
    std::optional<VendorRow> vendor_row(const Expr& e);
    // A row's Agni spelling (`M128`, `const f32*`, `u32`, NEON `f32x4`) as a type.
    Type vendor_type(const Module& owner, std::string_view spelled, Span span);
    // H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
    // `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
    // lowering bakes it into a per-value thunk.
    void vendor_immediate(const ArchIntrinsic& row, const std::string& name, size_t index,
                          const Expr& arg);
    bool vendor_intrinsic(E& e);
    // H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
    // over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
    // mul / add, no FMA, so a lane equals the scalar result bit for bit).
    const FastMathRole* fast_math_role(const Expr& e);
    static bool fast_math_operand(const Type& t);
    // The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
    // (an unsuffixed literal is f32 here).
    Type fast_math_type(const E& e);
    bool fast_math_call(E& e);
    // H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
    // knows (E0802); lowering folds profile features and reads the detected word otherwise.
    void has_feature_call(E& e);
    // `*p` nodes that are the projected root of a `&raw` operand: address only, no access.
    std::unordered_set<const Expr*> raw_operands;
    // A foreign name fails before its enclosing borrow or slice can run
    // foreign_root. Mark only the projected base, never an index or call argument.
    const Expr* borrowed_root = nullptr;
    struct BorrowRoot {
        const Expr*& slot;
        const Expr* saved;
        BorrowRoot(const Expr*& root, const Expr* place) : slot(root), saved(root) {
            while (place && (place->kind == Expr::Member || place->kind == Expr::Index) &&
                   !place->args.empty()) {
                place = place->args[0].get();
            }
            slot = place;
        }
        BorrowRoot(const BorrowRoot&) = delete;
        BorrowRoot& operator=(const BorrowRoot&) = delete;
        ~BorrowRoot() {
            slot = saved;
        }
    };
    // D667: places checked as places, not read as values (assignment targets, borrow / `&raw`
    // operands, member / index bases); any other place rooted at a raw `*p` is a value read.
    std::unordered_set<const Expr*> place_operands;
    struct PlaceMark {
        std::unordered_set<const Expr*>& set;
        const Expr* expr;
        PlaceMark(std::unordered_set<const Expr*>& marks, const Expr* marked)
            : set(marks), expr(marked) {
            set.insert(expr);
        }
        PlaceMark(const PlaceMark&) = delete;
        PlaceMark& operator=(const PlaceMark&) = delete;
        ~PlaceMark() {
            set.erase(expr);
        }
    };
    // D667: `let r = *p` copies the pointee out with no loan, like `p.read()` (D665): a value
    // read of a raw-rooted place whose type holds a borrow is E0102; `&*p` (D662) and writes
    // stay places. Generic instances re-check through `raw_value_read`.
    void raw_value_check(Expr& e);
    struct DepthRestore {
        size_t& depth;
        size_t saved;
        DepthRestore(size_t& d, size_t value) : depth(d), saved(d) {
            depth = value;
        }
        DepthRestore(const DepthRestore&) = delete;
        DepthRestore& operator=(const DepthRestore&) = delete;
        ~DepthRestore() {
            depth = saved;
        }
    };
    // D110: `move local.f..` of a field that needs cleanup -> record its path for lowering's
    // per-field drop flags. Whether the move is allowed is the borrow checker's call. In a
    // generic fn a field of a parameter type may need cleanup in some instance: record it too
    // (instances copy the paths; a flag whose field needs no cleanup there is never read).
    void record_partial_move(const Expr& moved);
    Enumeration* enum_named(const std::string& name, Span span,
                            std::shared_ptr<const TypeArguments> args = nullptr);
    std::optional<std::pair<Enumeration*, size_t>> variant_named(const std::string& name, Span span,
                                                                 ExpectedType expected = {},
                                                                 const Expr* path = nullptr);
    std::pair<const Field*, size_t> variant_field(const Enumeration& enumeration, size_t variant,
                                                  const std::string& name, Span span);
    std::vector<MatchArm::FieldTest::Range>
    validate_subpattern_values(const Type& type, std::vector<MatchValuePattern>& values);
    void check_match_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                                bool borrowed, Type::Form ref_form, const std::vector<size_t>& path,
                                bool& refutable, std::vector<std::string>& out_bindings);
    // A variant sub-pattern (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`): a tag test at `path`, then
    // its payload fields as sub-patterns below `path + [match_variant_step | v, field]`. The
    // rules of a variant arm apply (result form, destructor E0206, omitted payload fields).
    void check_variant_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                                  bool borrowed, Type::Form ref_form,
                                  const std::vector<size_t>& path, bool& refutable,
                                  std::vector<std::string>& out_bindings);
    void check_struct_match(Expr& e, const Type& type, bool borrowed, std::optional<Type> expected,
                            bool statement_context);
    // D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
    // bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
    // match rules (match_arm_body): one common type, `never` / leaving arms join any type.
    void check_if_expression(Expr& e, std::optional<Type> expected);
    // The end of an `if` expression's check: its type, and its statement form if it needs one.
    void if_arms_done(Expr& e, const std::optional<Type>& common, bool all_return, bool form);
    // D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
    // the then arm's one binding and no pattern) binds the payload like the `if let`
    // statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). It always takes the
    // statement form (`Stmt::IfLet` assigning the value).
    static bool if_let_name(const Expr& e);
    void check_if_let_name(Expr& e, std::optional<Type> expected);
    E local_name(const std::string& name, int symbol, const Type& type, Span span) const;
    // What each arm of a statement-form `if` does with its value.
    struct ArmTarget {
        enum Kind { Assign, Discard } kind;
        std::string name;
        int symbol = -1;
        Type type;
    };
    static bool if_form(const Expr& e);
    // An arm's statements followed by what it does with its value (a never call stays a call).
    S arm_block(MatchArm& arm, const ArmTarget& target);
    // D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
    // statement (a `match` statement for an `if let` pattern) whose arms run their statements
    // and then assign or discard their value; an `else if` value nests the same way.
    S if_statement(Expr& e, const ArmTarget& target);
    // D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
    // be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
    // pointer), member paths of those, and borrows of a local path (an address only).
    static bool inert_path(const Expr& e);
    static bool inert_operand(const Expr& e);
    // D1125: a statement-form `if` (registered) inside a larger expression of the statement at
    // `i` runs before the statement, into a fresh `$ifN` local read where it stood (`f(if ..)`,
    // `1 + if ..`, `let (a, b) = (if .., 2)`), when everything evaluated before it is inert
    // (inert_operand) and it runs on every path (not in a `match` arm or after `&&` / `||` /
    // `??`). Returns the statement's new index; what stays registered is E0901.
    template <class Registered>
    size_t hoist_statement_forms(Stmt& block, size_t i, const Registered& registered) {
        Stmt& st = *block.statements[i];
        std::vector<S> hoisted;
        bool blocked = false;
        auto hoist = [&](E& slot, bool borrowed) {
            const Type type = slot->type;
            const Span span = slot->span;
            const std::string name = "$if" + std::to_string(++if_form_locals);
            auto local = make_stmt();
            local->kind = Stmt::Binding;
            local->span = span;
            local->name = name;
            local->type = type;
            local->annotation = type;
            local->mutable_binding = true;
            local->symbol = symbols_.Bind(name, type, true, span);
            const ArmTarget target{ArmTarget::Assign, name, local->symbol, type};
            auto form = if_statement(*slot, target);
            E read = local_name(name, local->symbol, type, span);
            if (!borrowed && (type.needs_cleanup() || !type.copyable())) {
                auto moved = make_expr();
                moved->kind = Expr::Move;
                moved->text = "move";
                moved->type = type;
                moved->span = span;
                moved->args.push_back(std::move(read));
                read = std::move(moved);
            }
            slot = std::move(read);
            hoisted.push_back(std::move(local));
            hoisted.push_back(std::move(form));
        };
        auto visit = [&](auto& self, E& e, bool borrowed) -> void {
            if (!e || blocked) {
                return;
            }
            if (registered(e.get())) {
                if (borrowed && e->type.needs_cleanup()) {
                    // `&if ..` of an owner: the local would drop at the block end, not with the
                    // statement as a temporary does.
                    blocked = true;
                    return;
                }
                hoist(e, borrowed);
                return;
            }
            if (e->kind == Expr::Match ||
                (e->kind == Expr::Binary &&
                 (e->text == "&&" || e->text == "||" || e->text == "??"))) {
                if (!e->args.empty()) {
                    self(self, e->args[0], false);
                }
                blocked = true;
                return;
            }
            if (e->kind == Expr::Borrow && !e->args.empty() && inert_path(*e->args[0])) {
                return;
            }
            const bool borrows = e->kind == Expr::Borrow;
            const size_t n = e->args.size();
            for (size_t step = 0; step < n; ++step) {
                const size_t k = e->operands_first && n > 1 ? (step + 1) % n : step;
                self(self, e->args[k], borrows);
            }
            if (!inert_operand(*e)) {
                blocked = true;
            }
        };
        switch (st.kind) {
        case Stmt::Binding:
        case Stmt::Expression:
        case Stmt::Discard:
        case Stmt::Return:
            visit(visit, st.expr, false);
            break;
        case Stmt::Assign:
            if (st.op == "=" && st.place && inert_path(*st.place)) {
                visit(visit, st.expr, false);
            }
            break;
        case Stmt::If:
        case Stmt::IfLet:
            visit(visit, st.condition, false);
            break;
        case Stmt::Match:
            if (st.expr && st.expr->kind == Expr::Match && !st.expr->args.empty()) {
                visit(visit, st.expr->args[0], false);
            }
            break;
        default:
            break;
        }
        const size_t count = hoisted.size();
        block.statements.insert(block.statements.begin() + static_cast<std::ptrdiff_t>(i),
                                std::make_move_iterator(hoisted.begin()),
                                std::make_move_iterator(hoisted.end()));
        return i + count;
    }
    // D1121: the block statement at `i` holds a statement-form `if` (registered past `mark`)
    // as its whole value: `let x = if ..;` becomes `let x;` (no initializer: the lowering and
    // the borrow check take it as moved out) then the `if` statement assigning x; `return if
    // ..;` assigns a fresh `$if` local first; `discard if ..;` discards in each arm; `x = if
    // ..;` assigns x. Returns the index of the last statement it made. Any other place stays
    // E0901.
    size_t if_statement_form(Stmt& block, size_t i, size_t mark);
    void check_match(Expr& e, std::optional<Type> expected, bool statement_context);
    // L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
    // (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
    static const Expr* guard_move(const Expr& e);
    void match_guard(MatchArm& arm);
    // RF2.d.2 (P-011, D1068): a block yields no value (no implicit tail, explicit `return`), so
    // a block arm of a value-producing match must leave: it ends in `return` or a `never` call
    // (panic) on its one straight-line path. `break` / `continue` and nested control flow in
    // such an arm stay E0901 for now (the borrow checker walks the arm inside the expression).
    // D1107: an `if` expression arm `{ statements.. value }` (arm.expr after arm.body) takes the
    // same straight-line statements, and none may leave (the value would be unreachable).
    // D1121: an `if` expression arm may hold any statements: nested control flow, `break` /
    // `continue`, or `return` after it. Such an `if` takes its statement form once checked
    // (if_statement_form), so lowering and the borrow check see an `if` statement assigning
    // the value; `if_statement_form_needed` (member, beside allow_meta_receiver) tells
    // check_if_expression to register it.
    void value_match_block_arm(MatchArm& arm, bool if_arm);
    // D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
    // `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
    // natural type is void (Function::never_result), so a void call is checked without the
    // arms' expected type and leaves when the checked call terminates.
    bool void_call_value(const E& value);
    void match_arm_body(MatchArm& arm, std::optional<Type>& common, bool statement_context,
                        bool& all_return, bool if_arm = false);
    // Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
    // never overlap (E0311), so lowering may test them in any order; without `_` the patterns
    // must cover the whole domain (E0310).
    void check_value_match(Expr& e, const Type& type, std::optional<Type> expected,
                           bool statement_context);
    // These shortcuts take one unqualified type and a member. The parser keeps
    // both separators as dots in text, but `::` always requires module lookup.
    static bool simple_type_member_call(const Expr& e);
    bool char_from_u32(const Expr& e) const;
    // D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
    // unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
    // type: imported (any alias) or, inside the shipped std, by its bare name.
    bool retype_primitive(const Expr& e) const;
    // H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
    // (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
    // RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
    bool raw_view_call(const Expr& e) const;
    void expand_name(E& e);
    // R4c c5 (D472): `Pair<u8, u64> { .. }` / `new Pair<..> { .. }` (args on a struct
    // literal) and `Opt<u8>.some { .. }` / `Opt<u8>.none` (args on a generic enum's variant
    // path) name instances; other args on a type (`Pair<u8>.make()`) wait for slice 2.
    // A struct literal's written type: its args (`Pair<u8, u64> { .. }`), or for a bare
    // generic name the expected instance of that template (`let p: Pair<u8, u64> = Pair {..}`).
    // c5 slice 7 (D485): a bare generic literal (`Pair { a: 1u8, b: 2 }`) with no expected
    // instance infers the template's params from its field values like a generic call infers
    // from its args: a value that tells its type (name, borrow, typed literal) without being
    // checked binds first, anything else is checked alone (`2` -> i32) and coerced after.
    // `checked` marks the args already checked. Templates with const params need args.
    // `Opt.some { .. }` naming a generic enum template bare (no `Opt<u8>.some`).
    const Enumeration* bare_generic_variant(const Expr& e);
    std::optional<Type> infer_literal(E& e, const std::optional<Type>& expected,
                                      std::vector<bool>& checked);
    Type literal_type(const Expr& e, const std::optional<Type>& expected);
    bool template_path(const Expr& e);
    // c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
    // method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
    // lives in another module keeps E0901.
    // The text naming `name` of module `module_name` from this unit (own module, an imported
    // symbol, or an imported module's alias), or "" when it has none.
    std::string spelling_from_unit(const std::string& module_name, const std::string& name);
    // D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
    // target's method: the text becomes the target's template (`Flags.empty`) and its args
    // move onto the type, as if written `Flags<Feature>.empty()`.
    void alias_owner_call(const E& e);
    // IS1 A6 slice 2 (D720): `Vec3.Mul<f32>.mul(v, x)` calls the qualified member declared as
    // `Vec3.Mul<f32>.mul` (the parser leaves `Vec3.Mul.mul` with the args on the type; a
    // non-generic qualifier `Sq.Score.score(s)` is already its key). The written spelling must
    // match the declaration's (D719); anything else keeps the generic-call path.
    // D726: `m::Vec3.Mul<f32>.mul`, `Vec3.Mul<F>.mul` (module path, import alias, type
    // alias): the qualified member of this module or an import whose owner and qualifier
    // read the same once canonical. Returns the callee text find_function reads (the key,
    // behind the import's alias when foreign), or "" (the generic-call path).
    // is1-a7b review: the caller's reading of the qualifier wins; the owner's module reads it
    // only when the caller names no interface by it (a local `interface Mul` shadows). Members
    // of one canonical owner + qualifier in two modules -> E0416.
    std::string resolved_qualified_call(const std::string& owner_text, const Type& qualifier,
                                        const std::string& method, Span span);
    void qualified_member_call(const E& e);
    // H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
    // method chain on the place `m::S` (a qualified constant's members stay a value path).
    void static_path(Expr& e);
    void validate_qualification(const E& e);
    bool module_import(const std::string& name);
    void dereference_one(E& e);
    void dereference(E& e);
    std::pair<const Field*, size_t> field(const Type& type, const std::string& name, Span span,
                                          bool fail_missing = true);
    // `m.C.x.y` (as `m::C.x.y` folds): where `m.C` ends when `m` is a module and `C` one of its
    // constants or statics while `C.x.y` is no member of it; else npos.
    size_t qualified_value_end(const std::string& name);
    std::pair<Module*, std::string> qualified(const std::string& name, Span span);
    // A failed signature makes every call silent (D201).
    static Function* usable(Function* function);
    // R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
    // (owner params included): its bound param, else nullptr (a local `T` wins).
    const GenericParam* static_bound_param(const std::string& name) const;
    // R4-11 (D1011): `T.NAME` on a type parameter bounded by an interface declaring `const
    // NAME: X;` is an X whose value each instance takes from its conformance (instances.cpp
    // clone: bound_interface on a Name); `X.NAME` on a local type reads the conformance's
    // constant `X.NAME` like any constant. False when the name is neither. `index` = record
    // the name for the editor (false from hint(), which expression() follows).
    bool associated_constant(Expr& e, bool index = true);
    // D1113: `f32.from_bits(b)` = a static fn a module declares on a scalar type (`pub fn
    // f32.from_bits(..)` in std::math), found in this module or an imported one (as impl_method
    // scans); none -> nullptr and the dotted name stays a module path. Two homes = E0101.
    Function* scalar_static(const std::string& name, Span span);
    Function* find_function(const std::string& name, Span span);
    // R4c c3 (D115): `value.m(..)` on a type parameter: only its bounds give methods. The
    // requirement's signature with Self = the parameter, synthesized once per (param, name).
    std::map<std::pair<const GenericParam*, std::string>, std::unique_ptr<Function>> bound_methods;
    std::vector<std::unique_ptr<Function>> dyn_methods; // R4d d1: `&I` call callees
    Type bound_signature_type(const Type& want, const Type& self, Unit& owner, Span span,
                              const Interface* bound = nullptr);
    static bool MentionsRequirementSelf(const Type& t);

    // A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
    // requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
    // input), found on the synthesized parameters. Requirements carry only the written names,
    // never resolved indices, so the call site must resolve them or its loans fall on `self`.
    // D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
    static bool carried_projection(const Type& result, const std::string& param);
    static void requirement_borrow_sources(Function& f, const Function& requirement);
    // `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
    // and two bounds giving an unqualified `T.name` / `x.name` are E0416.
    Function* bound_method(const Type& type, const std::string& name, Span span,
                           const std::string* qualified = nullptr, bool fail_missing = true);
    // R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
    // interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
    // receiver, no generics of its own, no other `Self` in the signature.
    static std::string dyn_refusal(const Function& r);
    Unit& interface_unit(const Interface& interface);
    // R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
    // the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
    Function* dyn_method(const Type& receiver, const std::string& name, Span span);
    // A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
    Function* any_method(const Type& receiver, const std::string& name, Span span);
    // CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
    // fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
    Function* method_or_field(const Type& receiver, const std::string& name, Span span,
                              const Field** field, bool fail_missing = true);
    // R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
    // `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
    // env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
    // through like any `&I` (src/borrow), so the env stays borrowed while the ref lives.
    void fn_interface_coercion(E& e, const Type& target);
    // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
    // where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
    // every capture must be a `[move x]` (or a copied value without loans).
    void boxed_closure(E& e, ExpectedType expected, ExpectedType callback_result = {});
    void owned_interface_coercion(E& e, const Type& target);
    // `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
    // data pointer is the box); the source moves into the fat owner.
    void owned_closure_coercion(E& e, const Type& target);
    // R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
    // (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
    // requirement not callable through `&I`, D946). Layout: notes history.md#r4-foundations d1.
    void interface_coercion(E& e, const Type& target);
    // R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
    // the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
    // right); each binding must satisfy its bounds. Returns the substituted result type.
    static std::optional<size_t> parameter_index(const Function& f, const Type& t);
    static bool length_mentions_unbound(const Function& f, const Expr& e, const Bindings& bound);
    bool mentions_unbound(const Function& f, const Type& t, const Bindings& bound) const;
    // R4c c5: an instance's template and arguments (null for any other type).
    std::pair<const void*, const std::vector<Type>*> instance_parts(const Type& t) const;
    // Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
    const Type* array_list_element(const Type& t) const;
    // Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
    // a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
    bool unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound);
    // A `fn(A): R` bound signature with the call's inferred args substituted.
    Type substitute_signature(const Function& f, const Type& sig, const Bindings& bound);
    // R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
    // type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
    // enclosing generic fn's own Fn-bounded parameter of the same signature.
    bool meets_fn_bound(const GenericParam& p, const Type& sig, const Type& argument);
    // SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
    // to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
    // `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
    // conforming type. An `extern C fn(..)` pointer does not conform.
    std::optional<FnConformance> fn_conformance(const Type& argument) const;
    // The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
    std::optional<Type> fn_argument_signature(const Type& argument) const;
    // The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
    const GenericParam* fn_bounded(const Type& t) const;
    Type substitute(const Function& f, const Type& t, const Bindings& bound);
    static std::optional<Span> callable_argument_span(const Expr& call, const Function& f,
                                                      const GenericParam& p);
    Type substitute_call_result(const Expr& call, const Function& f, const Bindings& bound);
    bool satisfies(const Type& type, const Interface* interface);
    Type generic_call(E& e, const Function& f, const std::optional<Type>& expected, bool instance);
    // R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
    // searches this module, the enum's module and this module's imports (coherence keeps each
    // impl in the interface's or the type's module), never other modules; two matches = E0101.
    Function* impl_method(const Type& type, const std::string& name, Span span,
                          bool allow_miss = false);
    // c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
    // enum's module; nullptr when there is none (impl methods are impl_method's).
    Function* enum_method(const Type& type, const std::string& name, Span span);
    // IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
    // distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
    // each qualified call. nullptr when there is none.
    Function* qualified_candidate(const std::vector<Function*>& qualified, const Module& owner,
                                  const std::string& type_name, const std::string& name,
                                  Span span);
    // R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
    // stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
    // is checked as an argument), an int / float or StringView. Any loaded std unit counts
    // (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
    Function* sealed_method(const Type& type, const std::string& name);
    // D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
    // `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
    // on this error path only (the module is not loaded): the editor's open text first (the
    // loader's SourceProvider overlay), else the disk file.
    bool std_module_defines(std::string_view std_module, std::string_view owner,
                            std::string_view name) const;
    // D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
    // view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
    // loaded (D-C292): a name the module declares gets the import hint, any other the plain
    // unknown method (a typo).
    [[noreturn]] void sealed_missing_method(const std::string& shown, std::string_view std_module,
                                            std::initializer_list<std::string_view> owners,
                                            const std::string& name, Span span);
    Function* find_method(const Type& receiver_type, const std::string& name, Span span,
                          bool fail_missing = true);
    // H3.2a (history.md#layout-control "Packed", spec section 15 rule 2): a reference promises its
    // type's alignment, which a packed field place may not have.
    uint64_t natural_alignment(const Type& type);
    // H3.3a (history.md#layout-control "Bitfields", L18): a constant written to a
    // `@layout::bits(W)` field must fit W bits (run-time values: P0004 in lowering).
    void bit_constant(uint64_t width, const Type& field, const Expr& value);
    // H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
    void refuse_bitfield_borrow(const Expr& place, const std::string& what);
    void refuse_packed_borrow(const Expr& place, const std::string& what);
    void receiver(E& e, const Type& expected);
    // SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
    // binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
    void refuse_builtin_reference(const Function& f, Span span);
    // R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
    // constant) in a value position, else nullptr. Leaves every other name to lookup().
    Function* named_function_value(const std::string& name, Span span);
    // D-C369 (H6.1b): a generic fn named with explicit type args (`f<u32>`, `Box<u8>.cb`) as
    // a value: the args bind as for a call with no arguments (generic_call records the
    // instance and its link name; bounds, arity and inference errors are the call's), and the
    // pointer type is the substituted signature.
    Type generic_function_value(E& e, const Function& f);
    // The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
    // `bound` = a generic fn's instance args (D-C369).
    Type function_pointer_of(const Function& f, Span span, const Bindings* bound = nullptr);
    // A Fn-family bound erases the closure's 'from' clause. The generic body must
    // hold every possible input until the result dies. Slot zero is the callee,
    // including when an instance will call through a borrowed closure.
    void check_closure_bound_call(E& e, const Type& sig, bool lending = false);
    // R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
    // = the callee). False for every other call. `callee_checked`: args[0] is checked already
    // (CI.3: the Member a `v.f(x)` call through a fn-pointer field made).
    bool fn_pointer_call(E& e, bool callee_checked = false);
    // H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
    // C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
    void variadic_argument(E& arg);
    Binding lookup(const std::string& name, Span span);
    // R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
    // param / local and is not bound in the closure's own scopes. Checked before any module
    // constant / fn / import lookup, so a same-named module item cannot silently stand in for
    // the capture.
    void refuse_capture(const std::string& name, Span span);
    // RF2.d.7 (Veyl): a non-capturing literal generic over the enclosing fn's parameters (the
    // parser gave it them, D755).
    bool parametric_closure(const Function& f) const;
    // R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
    Function* capturing_closure(const std::string& name, Span span);
    void infer_closure(Function& f, ExpectedType output, bool force_body = false);
    // R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
    // `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
    // mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
    // gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
    void closure_value(E& e, Function& closure, const std::optional<Type>& expected,
                       ExpectedType output);
    // D746: does `x.m(..)` on a T take `self: &mut T`? A method found on a struct decides; an
    // unknown one (enum, impl, interface, missing) is conservatively mutating.
    // H4.6: does `callee(..)` take argument `index` as `&mut`? A free function of this module by
    // name; a closure parameter (`$param.f`) or capture (`$outer.f`, ScanClosure) by its
    // `fn(..)` pointer type. Anything else (a body local, an Fn-bounded value) is unknown: no.
    template <typename Sources>
    bool passes_mutably(const Function& closure, const Sources& sources, const std::string& callee,
                        size_t index) const {
        const auto mutable_slot = [&](const Type& held) {
            return held.form == Type::FnPointer && held.params && index < held.params->size() &&
                   (*held.params)[index].form == Type::MutableReference;
        };
        if (callee.starts_with("$param.")) {
            const auto name = std::string_view(callee).substr(7);
            const auto at = std::ranges::find_if(closure.parameters,
                                                 [&](const auto& p) { return p.name == name; });
            return at != closure.parameters.end() && mutable_slot(at->type);
        }
        if (callee.starts_with("$outer.")) {
            const auto name = std::string_view(callee).substr(7);
            for (size_t i = 0; i < closure.closure_captures.size() && i < sources.size(); ++i) {
                if (closure.closure_captures[i].name == name) {
                    const Type& held = sources[i].type;
                    return mutable_slot(held.reference() && held.element ? *held.element : held);
                }
            }
            return false;
        }
        const auto found = functions.find(callee);
        if (callee.empty() || found == functions.end() || !found->second ||
            index >= found->second->parameters.size()) {
            return false;
        }
        return found->second->parameters[index].type.form == Type::MutableReference;
    }
    bool mutating_method(const Type& type, const std::string& name);
    bool env_type_field_mutable(const Type& env, size_t i);
    // Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
    // type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
    static bool widens(const Type& from, const Type& to);
    static bool index_widens(const Type& from, const Type& to);
    void check_index_operand(E& idx);
    // This diagnostic precedes payload checking. Inspect literals and existing
    // bindings without invoking expression() or committing another diagnostic.
    bool field_may_match(const Expr& value, const Type& field) const;
    // A qualified constructor has already resolved through its module or alias.
    // Only a contextual .tag can acquire different identities in the two arms.
    bool variant_payload(const Expr& e, const Type& arm, const Enumeration* declared) const;
    static bool matches_payload(const Expr& e, const Type& arm);
    static bool cast_fits(const Expr& e, const Type& target);
    // The checker can diagnose just an operand, e.g. the x in -x or x+1.
    // Never attach a conversion to that operand in place of the whole RHS.
    bool whole_conversion(Span span) const;
    bool return_borrow_input(const Expr& e) const;
    [[noreturn]] void reject_mismatch(const E& value, const Type& target, std::string message,
                                      bool constructor = false,
                                      const Enumeration* declared = nullptr);
    void coerce(E& e, const Type& target);
    Wide integer(const Expr& e, const Type& t, bool negative = false);
    // c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
    // Yes when it holds no untyped number literal, or when it is (a member of) a call to a
    // generic fn whose result is a projection `T.Output` (its type comes from a conformance,
    // never from literal defaulting; `scale(v, 3.0).x != 6.0`).
    bool checkable_first(const E& e);
    double floating(const Expr& e, const Type& target);
    // H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
    // null.
    const Structure* atomic_structure(const Type& type) const;
    // The result type of an Atomic<T> method (hints), or nothing.
    std::optional<Type> atomic_method_type(const Type& receiver, const std::string& name,
                                           Span span);
    // The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
    Type memory_order_type(Span span) const;
    // E0861: an ordering argument must be a `MemoryOrder` case written at the call
    // (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
    std::string atomic_order(E& arg, std::string_view role);
    // E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
    // table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
    // the operation check only has the operation / T match left.
    void atomic_width(const Type& value, const AtomicOperation& op, Span span);
    // `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::PointerMethod
    // `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
    // cast_type = T); false when `e` is no Atomic<T> method.
    bool atomic_method(E& e);
    // `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
    // H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
    bool atomic_fence(E& e);
    // Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
    // mutable when the receiver is a mutable reference (the checker refines this by expectation).
    static std::optional<Type> array_method(const Type& receiver, const std::string& name);
    // H2.2a built-in methods on `T*` / `const T*` (history.md#raw-memory Provenance lowering,
    // Unsafe operations row 3; D588 for the `T*?` results).
    enum class PointerOperand : uint8_t { None, Count, Offset, Origin, Address, Value };
    struct PointerMethodInfo {
        bool unsafe;
        bool arithmetic; // needs a sized pointee (GEP element / size_of divisor)
        PointerOperand operand;
    };
    static std::optional<PointerMethodInfo> pointer_method_info(const std::string& name);
    // The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
    // when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
    std::optional<Type> pointer_method_type(const Type& receiver, const std::string& name,
                                            const TypeArguments* type_args);
    void pointer_method(E& e);
    // R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
    // failure on a non-type prefix (`local.field`), so Name checking may ask first.
    const Structure* c_enum_named(const std::string& name);
    // The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
    std::pair<const Structure*, const Structure::CEnumMember*>
    c_enum_member(const std::string& text, ExpectedType expected);
    // The member's value as a checked literal of the representation (sign kept as a unary).
    E c_enum_literal(const Structure::CEnumMember& member, Span span);
    // `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
    bool c_enum_constant(E& e, ExpectedType expected);
    // H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
    // `distinct D: T`. Both become the identity Expr::PointerMethod "distinct_repr" (args =
    // {operand}): D lowers to T, so lowering passes the value through.
    // The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
    // R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
    // suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
    static size_t from_suffix(std::string_view text, bool& raw);
    static size_t read_suffix(std::string_view text, bool& raw);
    static bool conversion_fits(const Structure* d, bool raw);
    // `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
    // the receiver is the constant, not a module alias (a local root is the usual receiver).
    // RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
    // (non-generic) enum or a `c enum` member, and no function has that name.
    bool payloadless_variant_receiver(const Expr& e);
    // Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
    // Explicit arguments can belong to m, but a constant cannot take type arguments.
    bool imported_constant_receiver(const Expr& e);
    bool constant_receiver(const std::string& text);
    std::optional<Type> distinct_conversion_type(const Expr& e);
    bool distinct_conversion(E& e);
    // `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
    // function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
    // module alias as a type would fail E0100.
    bool static_eq_candidate(const E& e);
    bool backed_enum_eq_method(E& e);
    // `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
    // name: {T, the member}, else nothing.
    std::optional<std::pair<Type, std::string>> int_static(const Expr& e) const;
    // A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
    // the method (its constant receiver folds); false leaves `e` untouched.
    bool int_constant_call(E& e);
    // `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
    // false when `e` is neither.
    // H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
    // methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::PointerMethod
    // "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
    // integer type T); a constant operand folds here, so constants and run time agree.
    bool int_method(E& e, const IntegerMethod* info = nullptr);
    // H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
    // `x.op(..)` becomes Expr::PointerMethod "float.<op>" (args = the receiver + its operands,
    // cast_type = the float type). Transcendentals call the correctly-rounded crux_math_*
    // runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
    Type float_method_type(Type receiver, const FloatMethod& method, Span span = {});
    // `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
    bool float_method(E& e);
    // H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
    // `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
    void simd_binary(E& e, bool logical, bool compare, bool shift);
    // H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
    // compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
    // `TxN` alias) become Expr::PointerMethod "simd.<op>" (args = the receiver first, then the
    // arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
    // never a constant (lowering builds it per lane, also at O0).
    static Type simd_receiver(Type receiver);
    // `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
    // member}, else nothing.
    std::optional<std::pair<Type, std::string>> simd_static(const Expr& e) const;
    void simd_arity(const E& e, size_t count, const std::string& what);
    void simd_lanes_need(const E& e, const Type& t, bool ok, const std::string& what);
    // `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
    // false when `e` is neither.
    bool simd_method(E& e);
    // `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
    // array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
    // E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
    // indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
    void simd_shuffle(E& e, const Type& t, Type& shuffled);
    // H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
    // operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
    // is refused: D inherits no arithmetic or ordering.
    void distinct_compare(E& e, const Structure& d, const Type& type);
    void backed_enum_compare(E& e, const Enumeration& en, const Type& type);
    // H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
    // `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::PointerMethod
    // (text = the method name, args as written). The view borrows the anchor reference when
    // given, else the pointer's own place (scoped like `&p`), so it never outlives either.
    // DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
    // view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
    // cut from one named `&mut` anchor are siblings that never conflict with each other; the
    // caller promises they are disjoint (the unsafe obligation).
    void raw_view(E& e);
    // D869: an instance of a struct / enum declared `<linear T>` is Linear when T's argument
    // is, whether or not a field holds a T by value: the declaration says the type may own a T
    // (a `T*` field owning a heap T: `thread::JoinHandle<R>`).
    template <typename Declaration>
    bool linear_argument(const Declaration& instance,
                         std::optional<std::unordered_set<std::string_view>>& seen) const {
        if (!instance.instance_of) {
            return false;
        }
        const auto& declared = instance.instance_of->generics;
        for (size_t i = 0; i < declared.size() && i < instance.instance_args.size(); ++i) {
            if (declared[i].linear && holds_linear(instance.instance_args[i], seen)) {
                return true;
            }
        }
        return false;
    }
    // D584 / D659: whether a value of `t` owns a Linear value: a `<linear T>` parameter, or an
    // aggregate (array, optional, result, `own`, struct field, enum payload) holding one, or
    // an instance whose `<linear T>` argument holds one (D869). Pointers and references never
    // own their referent. `seen` stops recursive instances.
    bool holds_linear(const Type& t,
                      std::optional<std::unordered_set<std::string_view>>& seen) const;
    // D666 / D668: one layout walker (laid_out), the IrTypes kept for the folded answers.
    lowering::IrTypes layout_types;
    std::optional<lowering::IrType> layout_type(const Type& t, std::set<std::string>& open);
    // H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
    // the call in the message.
    void link_table_check(const Type& t, Span span, const std::string& call);
    // L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
    void reflect_check(const Type& t, Span span);
    void validate_meta_annotation_type(const Type& ann, Span span);
    static std::string meta_short_type_name(const Program& program, const Type& t);
    void fold_meta_fn_query(E& e, bool has_only, const Function& target_fn, const Type& ann_type);
    void fold_meta_type_query(E& e, const std::string& method, const Type& target,
                              const Type* ann_type);
    // std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
    // `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
    // instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
    void reflect_builtin(E& e, const std::string& name);
    // UA.2 / UA.6: std::meta free builtins.
    std::optional<std::string> meta_builtin_name(const std::string& text) const;
    bool meta_builtin(E& e);
    // `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
    // layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
    // PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
    void layout_query(E& e, const std::string& name);
    // c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
    // declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
    // already proved every step a visible struct field.
    void index_offset_path(const Expr& path, Type at);
    // `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
    void offset_query(E& e);
    // `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
    // false or not constant = E0835 with the message. A block statement becomes the constant
    // `true` (no code); a module item is checked after the bodies' signatures resolve.
    // keep_operands: the checked condition stays so the LSP can hover the folded layout queries
    // inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
    // L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
    // false panics P0009 at the call with the message and the condition's source text. Becomes
    // Expr::PointerMethod "assert" (args = the condition); link_name carries the whole panic
    // text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
    void assertion(E& e);
    // RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
    // constant's copied tree: `P.x`, `ARR[1]`).
    static bool reads_literal_part(const Expr& e);
    // UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
    // call about a type that mentions a type parameter, so it folds only per instance. A bare
    // generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
    bool asks_generic_query(const Expr& e) const;
    void static_assertion(E& e, bool keep_operands = false);
    // H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
    // to Expr::PointerMethod (text = the name, cast_type = the target / element type).
    // `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
    // are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
    // A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
    static bool byte_operation_name(std::string_view name);
    void byte_operation(E& e, const std::string& name);
    // H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
    // Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::PointerMethod
    // (text = the function name, args as written); false for any other call.
    // SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
    // declares them bodiless; the facade re-exports them), not by a name list.
    bool memory_intrinsic_declared(const Module& owner, const std::string& name) const;
    std::optional<std::string> memory_intrinsic_name(const std::string& text);
    // R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
    // is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
    // new): u8*?` are unsafe (p must come from this trio with the same size + align). A
    // constant align that is not a power of two is E0844; a runtime one panics P0010.
    void raw_allocation(E& e, const std::string& name);
    bool memory_intrinsic(E& e, const std::optional<Type>& expected = std::nullopt);
    void invalidate_hint(const Expr* e) const;
    void invalidate_hint_tree(const Expr& e) const;
    E make_expr() const;
    E make_caller(Span span, const Type& caller_type) const;
    E clone_constant(const Expr& e, Span span) const;
    void clear_hint_cache();
    void array_base(E& e);
    // Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
    [[noreturn]] void pointer_operator(Span span);
    // `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
    // (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
    // is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
    // L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
    // from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
    void subslice(E& e, const std::optional<Type>& expected, int access = -1);
    static bool viewed_text(const Type& type);
    // L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
    // `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
    // text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
    // scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
    void text_slice(E& e, int access);
    // R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
    // already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
    // a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
    // becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
    void params_arguments(E& e, const Function& f);
    // R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
    // against the view's element type like an array literal element (literal typing, no extra
    // conversions); with no expected element (a generic `T` still unbound) the first element
    // types the rest. The array is a caller temporary that lives for the call; the result is
    // always a `Slice<T>` view of it.
    void params_pack(E& e, const std::optional<Type>& expected);
    void array_place(E& e);
    // A generic method's result binds only at the checked call (D468): no hint when it
    // mentions the method's parameters.
    // A method of a generic struct (D476) whose only generics are the owner's: the receiver's
    // instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
    std::optional<Type> method_hint(const Function* f, const std::optional<Type>& receiver = {},
                                    const TypeArguments* type_args = nullptr);
    // R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
    // type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
    static int direct_wrap(const Enumeration* enumeration, const Type& inner);
    int wrap_variant(const Type& outer, const Type& inner, Span span);
    const Enumeration* wrapping_enum(const Type& type) const;
    // `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
    // (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
    // return ok();`), so the wrap is the one `try` lowers.
    bool wrap_return(Stmt& st);
    // R4c c7 (spec 11 Operators): MethodCall nodes made from an operator on a user type, each
    // with the std::ops conformance method the operand types chose.
    std::unordered_map<const Expr*, Function*> operator_methods;
    // L-6 (D1045): the `Flags<E>` instance a `.a | ..` left variant literal is checked as.
    std::unordered_map<const Expr*, Type> flag_receivers;
    void site_expression(E& e, const Type& type, const Function* callee = nullptr,
                         size_t argument = 0);
    void check_move(Expr& move);
    // L-DX.2: only the value delivered to the caller moves. Check first, so a call named
    // ok or err stays a call and a copyable projection of an owner stays a copy.
    void move_return_value(E& e);
    // R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
    // transform handles it; its body checks like a sync body with `result` = the declared one.
    void async_signature(const Function& f);
    // L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
    // `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
    void resolve_operation(const Type& op, Span expr_span, Span err_span, const char* construct,
                           Type& out_type, InternedString& out_link,
                           std::shared_ptr<const InstanceCall>& out_call);
    E make_async_let_condition(Type out_type, InternedString out_link,
                               std::shared_ptr<const InstanceCall> out_call, Span span);
    // `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
    // value whose type implements std::task::Operation (E0921); the result is the operation's
    // (`R fails E` stays a result: `try await`).
    void await_expression(E& e);
    bool user_operand(const Type& t) const;
    // A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
    // std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
    // the conformances, the right operand's type picks among them. Returns false when the
    // operator stays built in. `!=` = `!a.eq(&b)`.
    // Search visible statement methods even when a private implementation was
    // rejected before registration, so the call retains its E0111 diagnostic.
    // Compare the resolved interface, including aliases and re-exports.
    std::vector<Function*> statement_operator_methods(const Type& left, const Interface* interface,
                                                      std::string_view method, const E& operand,
                                                      Span span);
    // L-6: element enums already given their one Flags<E> E0102.
    std::unordered_set<const Enumeration*> flag_enums_reported;
    // L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
    const Type* flags_element(const Type& type) const;
    // L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
    // a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
    // order, at most 32 variants). The node becomes that initializer; false = not a flags use.
    bool flag_literal(E& e, const Type& expected);
    static std::optional<std::pair<LangItem, std::string_view>>
    operator_interface_method(std::string_view op, bool is_unary, bool allow_comparison);
    bool operator_call(E& e, ExpectedType expected);
    // c7 slice 4 (D736, spec 11 Operators): `a[i]` on a user type (or a type parameter bounded
    // by ops::Index) is the place `*a.index(i)`, a shared borrow of `a`. A mutable use
    // (assignment, compound assignment, `&mut`, a `&mut self` receiver) switches the node to
    // `*a.index_mut(i)` through `mutable_index`. The value is the IndexMut function or null.
    std::unordered_map<const Expr*, Function*> index_places;
    Function* index_method(const Type& base, LangItem role, std::string_view method,
                           const E& index);
    bool index_operator(E& e, const std::optional<Type>& expected);
    // A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
    // `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
    // False when there is none or the base is not mutable (the caller reports E0104).
    bool mutable_index(Expr& place);

    static constexpr size_t max_deref_steps = 8;
    Function* lookup_deref_fn(const Type& base, LangItem role, std::string_view method, Span span,
                              bool fail_ambiguous = true);

    bool try_raw_pointer_deref_step(E& expr, Span span, const std::string& context);

    bool try_deref_step(E& receiver_expr, Span span);

    // Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
    // right side first (Stmt::value_first).
    static bool through_index_mut(const Expr* place);
    // RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
    // (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
    // optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
    // first would bind `T` to the payload and clash with the arguments.
    bool returns_bare_parameter(const E& e);
    std::optional<Type> deref_step_hint(Type cur, Span span);
    std::optional<Type> method_call_hint(Type cur, const std::string& method,
                                         const TypeArguments* type_args, Span span);
    std::optional<Type> member_field_hint(Type cur, const std::string& name, Span span);
    std::optional<Type> hint(const E& e);
    std::optional<Type> hint_uncached(const E& e);
    // c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
    // (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
    // The same choice as operator_call (left type's conformances, right operand picks among
    // several), without its diagnostics: no / several fits -> no hint. A scalar left with a
    // user right (`k * v`) takes the statement method's result.
    std::optional<Type> operator_hint(std::string_view op, std::optional<Type> left,
                                      std::optional<Type> right, const E* rhs);
    Wide fold(const std::string& op, Wide a, Wide b, Type t, Span span);
    static bool text_operand(const Expr& e);
    // D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
    // literal when every operand is constant text. Runtime text has no allocation-free value:
    // `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
    void concatenate_text(E& e);
    // A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
    // lowering names the receiver once per step, so only side-effect-free paths qualify.
    E receiver_path(const Expr& e) const;
    E handler_number(uint64_t value, Span span) const;
    E handler_cast(E value, const char* type) const;
    // `,alignment:format` of one hole (D605 / D611 / D614): alignment = a signed integer
    // literal, format = one of `D X x B` (integers) or `F` (floats, D1116) + optional digits
    // (<= the .NET cap).
    struct HoleFormat {
        int64_t align = 0;
        char spec = 0;
        uint64_t digits = 0;
        bool has_digits = false;
    };
    HoleFormat hole_format(const Expr& join);
    // R5.9a (history.md#string-format Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")`
    // on a `std::fmt::Buffer` becomes `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"),
    // buf.fmt_unsigned(..), ..)`, a call whose `Slice<bool>` of steps all run left to right before
    // the receiver borrow (operands_first): every hole runs once even after an overflow. SA.6 slice
    // 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not loaded (then no
    // type is a handler).
    const Interface* handler_marker() const;
    const Interface* describe_interface() const;
    bool interpolation_handler(E& e);
    // Only name the operand type once expression checking has resolved it. A missing
    // enclosing failure contract is diagnosed before inspecting the operand.
    [[noreturn]] void reject_try(diagnostic_rules::Rule rule, const Expr& attempt,
                                 std::string message, std::string note,
                                 const Expr* operand = nullptr);
    // Every value borrow analysis and lowering track spends its result positions here.
    void expression(E& e, ExpectedType expected = {}, ExpectedType callback_result = {});
    void expression_value(E& e, ExpectedType expected, ExpectedType callback_result = {});
    // R6a.4e (D850): the statement `[try] io::println($"..");` (any `@runtime::print` fn;
    // `discard`, `return` and a statement `match` scrutinee) becomes `{ var $printN =
    // $print_homeU.Printer.to(kind); [try] $printN.try_write($".."); }`: a hidden handler local
    // (the callee module's `fmt::Handler` type, SA.6 slice 2) takes the text through the handler
    // protocol (stack buffer, no heap). `$print_homeU` is a hidden alias of the callee's module,
    // so a bare `import std::io::println;` works too.
    size_t print_handlers = 0;
    // SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
    // `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
    static std::optional<uint64_t> print_stream(const Module& home, const std::string& leaf);
    // SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
    // name), empty when there is none or more than one.
    std::string print_handler_type(const Module& home) const;
    bool print_statement(Stmt& st);
    // L1 slice 2: whether a struct type (an instance answers by its template) declares method
    // `name`, without the lookup's diagnostics.
    bool has_method(Type type, const std::string& name);
    E method_call(E receiver, const std::string& method, Span span) const;
    // L1 slice 2 (D631, D-C265): the parser wrote `for (x in xs)` as the view index loop
    // `{ [let $aN = v;] let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
    // { let x = &$sN[$iN]; body } }`. `told` = the iterable's type. Arrays / views keep it. A
    // container with `as_slice()` (`as_mut_slice()` for `&mut xs`) keeps the index loop over
    // that view. Anything with `next()` (std::iter::Iterator), or with `iter()` / `iter_mut()`
    // giving one, becomes `{ .. var $sN = it; for (; true;) { if let x = $sN.next() { body }
    // else { break; } } }`, so labels / `continue` still target the loop.
    // L1 slice 5 (D631, D-C268): `for (x in r)` over a std::ops::Range / RangeInclusive value
    // counts a copy: `{ var $sN = r; for (; $sN.start < $sN.end; $sN.start += 1) { let x =
    // $sN.start; body } }` (`<=` for RangeInclusive), the same counting loop as `a..b`.
    void range_value_form(Stmt& st, size_t at, bool inclusive, bool borrowed);
    static void promote_loop_element_borrow_mut(Stmt& st);
    void for_in_form(Stmt& st, size_t at, const std::optional<Type>& told);
    [[noreturn]] void reject_ignored_result(const Stmt& st,
                                            std::optional<size_t> try_group_end = {});
    bool statement(Stmt& st, bool own_scope = true);

    // `base.field` once `base` is checked (the Member case; CI.3 a fn-pointer field callee).
    void member_of_checked_base(E& e);
    // Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
    // calls around it have too few arguments. In a probe analysis the arguments of a call with
    // the wrong argument count are still checked (their errors dropped), so a nested call is
    // indexed before the count error ends the declaration.
    void probe_arguments(E& e, bool instance);

  public:
    Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report);
    Checker(Program& program, Unit& unit, SemanticOptions options, Source& source_override,
            uint64_t* bodies_checked);
    void init_worker_from(Checker& parent);
    bool focused_cursor() const noexcept;
    const Function* canonical_current_fn(const Function* f) const noexcept;
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
    // diagnostics (P3.4b s8 L4).
    void register_functions();
    void constants();
    void check_constant(Constant& c);
    // L-7 slice 3: const items calling a `const fn` (or naming such an item), checked in the
    // body pass after this unit's const fn bodies.
    std::vector<Constant*> call_constants;
    std::unordered_set<std::string> call_names;
    bool holds_const_call(const Expr& e);
    const Function* const_callee(const Expr& call, bool any) const;
    // Runs a checked constant expression that did not fold through `const fn` calls; an
    // evaluation failure is E0835 naming `what` (the constant context).
    // `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
    void run_const_calls(E& e, const std::string& what, bool always = false);
    const_eval::Generics const_generics();
    bool calls_const_fn(const Expr& e) const;
    // L-7 slice 3: a const fn's checked body within the v1 subset may run at compile time
    // (const_ready); anything else is E0901 naming the construct.
    void const_fn_subset(Function& f);
    // Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
    static void spelled(const Expr& e, std::vector<std::string>& calls,
                        std::vector<std::string>& names);
    static void spelled(const Stmt& st, std::vector<std::string>& calls,
                        std::vector<std::string>& names);
    // L-7 slice 3 review: a const fn body may read a const item that itself calls a const fn
    // (`const S = sq(3); const fn g(x) { return x + S; }`), so bodies and call constants go in
    // dependency order: a body after the call constants it names, a constant after every
    // const fn its calls reach. What a cycle leaves keeps the old order (fns, then items).
    std::vector<std::pair<Function*, Constant*>> const_order(const std::vector<Function*>& fns);
    // D671: const items whose initializer holds memory::size_of / align_of / offset_of, checked
    // once struct fields and instances resolve (array lengths and signatures cannot name them).
    std::vector<Constant*> late_constants;
    // A const naming a late const is late too, kept in module order (forward const-to-const
    // references stay unsupported), so a chain folds in dependency order.
    std::unordered_set<std::string> late_names;
    // D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
    // too; imports check first (constants() and layout_constants() run deps first).
    bool names_imported_late_constant(const Expr& e);
    bool holds_layout_query(const Expr& e);
    // HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
    // or not (an unused `big = 300` on u8 passed before; uses check the same literal).
    void c_enum_ranges(const Structure& d);
    static E clone_parsed_expr(const Expr& src);
    void backed_enum_ranges(Enumeration& en);
    void layout_constants();
    static bool names_pending(const Expr& e, const std::unordered_set<std::string>& pending,
                              const std::string& self);
    // H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
    // constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
    // alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
    void static_value(GlobalDeclaration& g);
    // Returns the static aggregate form if `init` is an array / literal / optional / enum
    // constructor (every sub-value folded into `g.image` at `offset`), else false.
    bool static_aggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g,
                          bool check_privacy = true);
    // RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
    // reading its hidden constant (checked in the struct's own module), else nullptr.
    E field_default(const Structure& structure, size_t index, Span span);
    // RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
    // the borrow checker, the shared text global in lowering).
    static void view_constant_use(Expr& e, const Constant& c);
    // PF1.c (P-007): the first element of a checked composite constant that is not a folded
    // scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
    static const Expr* non_constant_element(const Expr& e);
    // PF1.c: a use of a composite constant = a fresh copy of its checked tree at `span`. Scalar
    // leaves become bare folded literals (no symbol, no link name), so the copy refers to
    // nothing of the defining module and reads the same in any function or module.
    E composite_use(const Expr& e, Span span) const;
    // L-7 slice 4b: a const fn's result value of `type` as a checked composite constant tree
    // (ArrayLiteral / Initializer over folded leaves, the PF1.c form). A part the Machine
    // cannot express (an enum, a missing field) becomes a bare Name non_constant_element names.
    E constant_tree(const const_eval::Value& v, const Type& type, Span span);
    void static_const_value(const const_eval::Value& v, const Type& type, uint64_t offset,
                            GlobalDeclaration& g, Span span);
    // Writes the constant `init` of `type` into `g.image` at `offset`, evaluating literals,
    // composite constants, and checked `const fn` initializers uniformly via `const_eval`.
    void static_image(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g);
    void constant(Constant& c);
    const std::vector<ConstForReq>& const_for_reqs() const;
    const std::vector<StaticAssertReq>& static_assert_reqs() const;
    const std::vector<ConcreteGenericCall>& concrete_calls() const;
    const std::vector<GenericCallEdge>& generic_edges() const;
    void check_void_calls();
    void check_bench_signature(const Function& f);
    bool run_single_body_serial(Function& f, bool focused);

    void run_serial_prefix(bool executable);

    void run_post_bodies(bool focused);

    void run(bool executable);

    static WorkerOutcome run_speculative_worker(Checker& parent, Function& orig,
                                                bool is_synthesized, BodyResult& br);

    void commit_worker_outcome(Function& orig, WorkerOutcome& out, BodyResult& br,
                               bool commit_summary);
    static void annotation_value_text(const const_eval::Value& v, const Type& type,
                                      const Program& program, std::ostringstream& out);
    static void annotation_display_text(const const_eval::Value& v, const Type& type,
                                        const Program& program, std::ostringstream& out);
    template <typename MaskText> void check_user_annotations(const MaskText& mask_text) {
        const auto bridge_bail = [&]() {
#if defined(__cpp_exceptions)
            // Wave R6e: remove once BodyScheduling.cpp checks aborted()
            if (bail_ == BailKind::kStop) {
                clear_bail();
                throw Stop{};
            }
#endif
        };
        const auto check_list = [&](std::vector<UserAnnotation>& list, uint8_t target_bit,
                                    std::string_view site_kind) {
            std::unordered_set<std::string> seen;
            for (auto& ua : list) {
                recover_nonthrowing(s, [&] {
                    auto selected = FindModuleMember(program, unit, ua.path);
                    if (!selected) {
                        fail_nonthrowing(s, "E0801", "unknown annotation '@" + ua.path + "'",
                                         ua.path_span);
                        return;
                    }
                    Module* target_mod = selected->first;
                    const std::string& member = selected->second;
                    const Unit* target_unit = FindUnitByModule(program, target_mod->name);
                    const Structure* target_struct = nullptr;
                    for (const auto& st : target_mod->structures) {
                        if (st.name == member) {
                            target_struct = &st;
                            break;
                        }
                    }
                    if (!target_struct) {
                        bool exists = false;
                        for (const auto& en : target_mod->enumerations) {
                            exists = exists || en.name == member;
                        }
                        for (const auto& al : target_mod->aliases) {
                            exists = exists || al.name == member;
                        }
                        for (const auto& c : target_mod->constants) {
                            exists = exists || c.name == member;
                        }
                        fail_nonthrowing(s, "E0801",
                                         exists ? "'@" + ua.path +
                                                      "' is not a `@meta::annotation` struct"
                                                : "unknown annotation '@" + ua.path + "'",
                                         ua.path_span);
                        return;
                    }
                    if (target_mod != &module && !target_struct->public_symbol) {
                        fail_nonthrowing(s, "E0111",
                                         "annotation struct '" + target_struct->name +
                                             "' is private to module " + target_mod->name,
                                         ua.path_span);
                        return;
                    }
                    if (target_struct->poisoned) {
                        record_poisoned();
                        return;
                    }
                    if (target_struct->meta_annotation_targets == 0) {
                        fail_nonthrowing(s, "E0801",
                                         "'" + target_struct->name +
                                             "' is not declared with `@meta::annotation`",
                                         ua.path_span);
                        return;
                    }
                    if ((target_struct->meta_annotation_targets & target_bit) == 0) {
                        fail_nonthrowing(s, "E0801",
                                         "'@" + ua.path + "' attaches to " +
                                             mask_text(target_struct->meta_annotation_targets) +
                                             ", not this " + std::string(site_kind),
                                         ua.span);
                        return;
                    }
                    const std::string canonical = target_mod->name + "." + target_struct->name;
                    if (!seen.insert(canonical).second) {
                        fail_nonthrowing(s, "E0803",
                                         "repeated annotation '@" + ua.path + "' on this " +
                                             std::string(site_kind),
                                         ua.span);
                        return;
                    }
                    // Record LSP references for `@m::X` so definition/hover work even if init
                    // fails.
                    if (target_unit && !ua.segment_spans.empty()) {
                        if (ua.segment_spans.size() >= 2) {
                            Span mod_span{ua.segment_spans.front().start,
                                          ua.segment_spans[ua.segment_spans.size() - 2].end};
                            IndexLink(program, s, mod_span, describe_module(*target_unit));
                        }
                        IndexLink(program, s, ua.segment_spans.back(),
                                  describe(*target_unit, *target_struct));
                    }
                    if (!ua.init) {
                        return;
                    }
                    AstArenaPauseGuard pause;
                    auto checked_expr = crux::make_expr(std::move(*ua.init));
                    invalidate_hint_tree(*checked_expr);
                    const size_t before = s.diagnostics.size();
                    const Unwind restore(*this);
                    const bool ok = recover_nonthrowing(
                        s, [&] { expression(checked_expr, target_struct->type); });
                    if (aborted()) {
                        ua.init = to_shared_expr(std::move(checked_expr));
                        return;
                    }
                    for (size_t di = before; di < s.diagnostics.size(); ++di) {
                        if (s.diagnostics[di].code != "E0111") {
                            s.diagnostics[di].code = "E0802";
                        }
                    }
                    ua.init = to_shared_expr(std::move(checked_expr));
                    if (!ok) {
                        return;
                    }
                    const auto hooks = const_generics();
                    const auto outcome = const_eval::expression(
                        *ua.init, [&](const Expr& call) { return const_callee(call, false); },
                        &hooks);
                    if (!outcome.error.empty() || !outcome.full) {
                        fail_nonthrowing(
                            s, "E0802",
                            "annotation '@" + ua.path + "': " +
                                (outcome.error.empty() ? "value is not a compile-time constant"
                                                       : outcome.error),
                            outcome.at.end > outcome.at.start ? outcome.at : ua.span);
                        return;
                    }
                    E tree = constant_tree(*outcome.full, target_struct->type, ua.span);
                    if (const Expr* bad = non_constant_element(*tree)) {
                        fail_nonthrowing(s, "E0802",
                                         "annotation '@" + ua.path +
                                             "' did not evaluate to a compile-time constant",
                                         bad->span);
                        return;
                    }
                    std::ostringstream canon_out, disp_out;
                    annotation_value_text(*outcome.full, target_struct->type, program, canon_out);
                    annotation_display_text(*outcome.full, target_struct->type, program, disp_out);
                    ua.resolved_struct = canonical;
                    ua.canonical_value = canon_out.str();
                    ua.display_value = disp_out.str();
                    ua.evaluated = to_shared_expr(std::move(tree));
                });
                if (aborted()) {
                    return;
                }
            }
        };
        for (auto& structure : module.structures) {
            if (!structure.user_annotations.empty()) {
                check_list(structure.user_annotations, 1U << 0, "struct");
                if (aborted()) {
                    bridge_bail();
                    return;
                }
            }
            for (auto& f : structure.fields) {
                if (!f.user_annotations.empty()) {
                    check_list(f.user_annotations, 1U << 2, "field");
                    if (aborted()) {
                        bridge_bail();
                        return;
                    }
                }
            }
        }
        for (auto& enumeration : module.enumerations) {
            if (!enumeration.user_annotations.empty()) {
                check_list(enumeration.user_annotations, 1U << 1, "enum");
                if (aborted()) {
                    bridge_bail();
                    return;
                }
            }
            for (auto& variant : enumeration.variants) {
                if (variant.inactive) {
                    continue;
                }
                if (!variant.user_annotations.empty()) {
                    check_list(variant.user_annotations, 1U << 3, "variant");
                    if (aborted()) {
                        bridge_bail();
                        return;
                    }
                }
                for (auto& f : variant.fields) {
                    if (!f.user_annotations.empty()) {
                        check_list(f.user_annotations, 1U << 2, "field");
                        if (aborted()) {
                            bridge_bail();
                            return;
                        }
                    }
                }
            }
        }
        for (auto& f : module.functions) {
            if (!f.poisoned && f.destructor_target.empty() && !f.user_annotations.empty()) {
                check_list(f.user_annotations, 1U << 4, "fn");
                if (aborted()) {
                    bridge_bail();
                    return;
                }
            }
        }
    }
    void body(Function& f);

  public:
    // Phase 7A: Prepare a fresh Checker on an already-checked unit whose declarations, constants,
    // globals, and annotations are unchanged, so only its plain function bodies need rechecking.
    void prepare_for_body_recheck();

    void check_plain_body(Function& f);
    [[nodiscard]] static std::expected<void, SummaryStale> schedule_bodies(
        Program& program, const PhaseUnits& phase_units,
        std::vector<std::unique_ptr<Checker>>& checkers, DeclarationRecovery& recovery,
        AssociatedChecks& associated_checks,
        std::vector<DefaultConformanceUse>& default_conformance_uses, CheckIndex& check_scope,
        BodyCheckRunStats& total_stats, const PassReport* report, bool executable);
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_CHECKER_INTERNAL_HPP_
