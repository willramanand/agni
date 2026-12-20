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
#include <cstdint>
#include <cstring>
#include <functional>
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
namespace {

// Non-replayable body effect (e.g. Closure) that still taints plain functions conservatively.
void record_body_effect(Program& program, SummaryEffect effect) {
    if (auto* ctx = active_body_ctx) {
        if (ctx->replaying_effects) {
            return;
        }
        ++ctx->non_replayable_effects;
        if (ctx->trace_effects) {
            ctx->active_effects.Add(effect);
        }
        return;
    }
    if (auto* summaries = program.body_summaries; summaries && summaries->replaying_effects) {
        return;
    }
    ++program.body_effects;
    if (auto* summaries = program.body_summaries; summaries && summaries->trace) {
        summaries->active_effects.Add(effect);
    }
}

// P2 b4: grows whenever a body check adds program-wide state (every registry a body may add to).
// Memos are left out: they hold the same answer whoever fills them.
uint64_t registry_effect_mark(const Program& program) {
    uint64_t mark = 0;
    mark += program.structures ? program.structures->size() : 0;
    mark += program.enumerations ? program.enumerations->size() : 0;
    mark += program.conformances.size() + program.associated_types.size() +
            program.associated_consts.size() + program.conformance_methods.size() +
            program.conformance_homes.size() + program.conformance_conditions.size() +
            program.sealed_methods.size() + program.instance_bound_checks.size() +
            program.alias_bound_checks.size() + program.deferred_copy.size() +
            program.deferred_bounds.size() + program.deferred_storage.size() +
            program.unsettled_instances.size() + program.result_shapes.size() +
            program.closure_environments.size() + program.async_polls.size() +
            program.structure_instances.size() + program.enumeration_instances.size() +
            program.tuple_structures.size() + program.const_functions.size();
    return mark;
}

}  // namespace

EffectCaptureScope::EffectCaptureScope(const Program& p) : program_(p) {
    if (auto* active = active_body_ctx) {
        if (!active->recording_plain || active->replaying_effects) {
            return;
        }
        ctx_ = active;
        entered_ = true;
        ++ctx_->effect_scope_depth;
        return;
    }
    auto* s = p.body_summaries;
    if (!s || !s->recording_plain || s->replaying_effects) {
        return;
    }
    summaries_ = s;
    entered_ = true;
    if (s->effect_scope_depth == 0) {
        s->scope_entry_reg = registry_effect_mark(p);
    }
    ++s->effect_scope_depth;
}
// Nested operations contribute to the outer registry delta. Recording
// them again would replay the same effect twice.
std::optional<EffectRecorder> EffectCaptureScope::Recorder() const {
    if (ctx_ && !ctx_->capture_failed && ctx_->effect_scope_depth == 1) {
        return EffectRecorder(program_, ctx_->current_plain_fn, ctx_->capture_failed,
                              ctx_->result ? &ctx_->result->effects : nullptr,
                              ctx_->trace_effects ? &ctx_->active_effects : nullptr);
    }
    if (summaries_ && !summaries_->capture_failed && summaries_->effect_scope_depth == 1) {
        return EffectRecorder(program_, summaries_->current_plain_fn, summaries_->capture_failed,
                              &summaries_->pending_effects,
                              summaries_->trace ? &summaries_->active_effects : nullptr);
    }
    return std::nullopt;
}
EffectCaptureScope::~EffectCaptureScope() {
    if (!entered_) {
        return;
    }
    if (ctx_) {
        --ctx_->effect_scope_depth;
        return;
    }
    --summaries_->effect_scope_depth;
    if (summaries_->effect_scope_depth == 0) {
        summaries_->scope_reg_delta +=
            registry_effect_mark(program_) - summaries_->scope_entry_reg;
    }
}

namespace {
static E synthesize_caller(Span span, const Type& caller_type, const Function* current_function) {
    auto call = make_expr();
    call->kind = Expr::PointerMethod;
    call->text = "caller_location";
    call->type = caller_type;
    call->span = span;
    call->link_name = current_function ? current_function->name : "<top>";
    call->is_place = false;
    return call;
}
} // namespace
} // namespace crux
// H9.2b (D-C69), L-7 slice 2: true when `t` can be a `load_table` / `resolve_table` table: a
// `reflect c struct` whose fields are all `pub` (std::dylib walks its std::reflect descriptor,
// which lists only pub fields) and each one pointer word (an `extern C fn` pointer, a raw
// pointer or the null-niche optional of either) at its natural place. Else false and `why`
// says which field (E0872 text).
bool crux::symbol_table_shape(const Program& program, const Type& t, std::string& why) {
    const auto found =
        t.form == Type::Named ? program.structures->find(t.name) : program.structures->end();
    if (found == program.structures->end() || !found->second->c_layout || found->second->c_union ||
        !found->second->reflect) {
        why = "type " + display_diagnostic_type(program, t) +
              " cannot be a symbol table: it must be a `reflect c struct` of `pub` "
              "`extern C fn(..)` pointers and raw pointers";
        return false;
    }
    const auto& structure = *found->second;
    if (structure.fields.empty()) {
        why = "symbol table " + display_diagnostic_type(program, t) + " has no fields to resolve";
        return false;
    }
    // Word i must sit at i * pointer size: a `@layout::packed` cap below one word or a field's
    // `@layout::align` / `@layout::bits` would move it.
    const std::uint64_t word = program.target ? program.target->pointer_bits / 8 : sizeof(void*);
    if (const auto cap = layout::PackedCap(structure.annotations); cap != 0 && cap < word) {
        why = "symbol table " + display_diagnostic_type(program, t) +
              " is packed below one pointer word: its fields would not sit at one pointer each";
        return false;
    }
    for (const auto& field : structure.fields) {
        const Type& type = field.type;
        for (const auto& a : field.annotations) {
            if (a.space == "layout" && (a.name == "align" || a.name == "bits")) {
                why = "field '" + field.name + "' of symbol table " +
                      display_diagnostic_type(program, t) + " carries `@layout::" + a.name +
                      "`: a table field is exactly one pointer word at its natural place";
                return false;
            }
        }
        const bool optional = type.form == Type::Optional && type.element &&
                              (type.element->c_fn_pointer() || type.element->pointer());
        if (!optional && !type.c_fn_pointer() && !type.pointer()) {
            why = "field '" + field.name + "' of symbol table " +
                  display_diagnostic_type(program, t) + " has type " +
                  display_diagnostic_type(program, type) +
                  ": a table holds only `extern C fn(..)` pointers, raw pointers (`T*` / "
                  "`const T*`) and their optionals";
            return false;
        }
        if (!field.public_symbol) {
            why = "field '" + field.name + "' of symbol table " +
                  display_diagnostic_type(program, t) +
                  " is not `pub`: the table is filled from its reflect descriptor, which lists "
                  "only pub fields";
            return false;
        }
    }
    return true;
}
crux::E crux::clone_constant_expr(const Expr& e, Span span) {
    auto c = make_expr();
    c->span = span;
    c->type = e.type;
    c->constant = e.constant;
    c->floating_constant = e.floating_constant;
    if (e.constant || e.floating_constant) {
        c->kind = e.kind == Expr::Boolean ? Expr::Boolean
                  : e.floating_constant   ? Expr::Float
                                          : Expr::Integer;
        c->literal = e.literal == Expr::Literal::Char || e.literal == Expr::Literal::Byte
                         ? e.literal
                         : Expr::Literal::Number;
        c->text = e.text;
        return c;
    }
    c->kind = e.kind;
    c->text = e.text;
    if (e.kind == Expr::Variant) {
        c->symbol = e.symbol;
    }
    c->cast_type = e.cast_type;
    c->literal = e.literal;
    c->count = e.count;
    c->tree_depth = e.tree_depth;
    c->rest_defaults = e.rest_defaults;
    c->module_segments = e.module_segments;
    c->type_args = e.type_args;
    c->link_name = e.link_name;
    c->field_names = e.field_names;
    c->field_indices = e.field_indices;
    for (const auto& arg : e.args) {
        c->args.push_back(clone_constant_expr(*arg, span));
    }
    return c;
}
namespace crux {
namespace {
// L4: the type of `@build::embed(...)`: a shared view of static bytes.
Type embed_bytes_type() {
    return Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
}
// L4: the type of `@build::embed_dir(...)`: `Slice<(StringView, Slice<u8>)>`.
Type embed_dir_type(Program& program, Unit& unit, Span span) {
    const Type sv = StringViewType(program, ActiveUnitSource(unit), span);
    const Type bytes = embed_bytes_type();
    const Type pair = program.navigating ? Type::tuple({sv, bytes})
                                         : MakeTuple(program, &unit, {sv, bytes}, span);
    return Type::compose(Type::SharedReference, Type::array(pair, Type::unsized));
}
} // namespace
const Expr* raw_view_pointer_root(const Expr& pointer) {
    const Expr* p = &pointer;
    while (p->kind == Expr::PointerMethod && p->type.pointer() && !p->args.empty() &&
           p->args[0]->type.pointer()) {
        p = p->args[0].get();
    }
    if (p == &pointer || !p->is_place) {
        return nullptr;
    }
    for (const Expr* q = p; q; q = q->kind == Expr::Member ? q->args[0].get() : nullptr) {
        if (q->kind == Expr::Name) {
            return q->symbol >= 0 ? p : nullptr;
        }
        if (q->kind != Expr::Member || q->args.empty()) {
            return nullptr;
        }
    }
    return nullptr;
}
bool thread_marker(const Program& program, const Type& type, ThreadMarker marker) {
    return MarkerType(program, type, marker == ThreadMarker::Share);
}
namespace {
// `T.from_le_bytes([..])` / `from_be_bytes` / `from_ne_bytes` on an integer T: an array literal
// argument that folds to a scalar (H7.1), so it is no composite constant.
static bool int_bytes_call(const Expr& e) {
    if (e.kind != Expr::Call || e.args.size() != 1 || !e.args[0] ||
        e.args[0]->kind != Expr::ArrayLiteral) {
        return false;
    }
    const auto dot = e.text.find('.');
    if (dot == std::string::npos) {
        return false;
    }
    const std::string_view member = std::string_view(e.text).substr(dot + 1);
    return Type{e.text.substr(0, dot)}.integer() &&
           (member == "from_le_bytes" || member == "from_be_bytes" || member == "from_ne_bytes");
}
// Struct, variant, `new` or array value anywhere in an initializer (iterative: parser-bounded
// but untrusted depth). The byte array of `T.from_le_bytes([..])` folds to a scalar: not one.
bool composite_value(const Expr& root) {
    std::vector<const Expr*> pending{&root};
    while (!pending.empty()) {
        const Expr& e = *pending.back();
        pending.pop_back();
        if (int_bytes_call(e)) {
            for (const auto& byte : e.args[0]->args) {
                if (byte) {
                    pending.push_back(byte.get());
                }
            }
            continue;
        }
        switch (e.kind) {
        case Expr::Initializer:
        case Expr::Variant:
        case Expr::New:
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
            return true;
        default:
            break;
        }
        for (const auto& arg : e.args) {
            if (arg) {
                pending.push_back(arg.get());
            }
        }
    }
    return false;
}
// R4c c2 slice 4 (D570): a resolved impl target other than a struct: an enum or a primitive
// scalar (integer, float, bool, char). Composites and parameters stay E0901.
// R4b b7 (D745): whether place `e` is reached through a shared reference (`self.m` with
// `self: &M`): a `&mut` field read there grants no write access (`&` of `&mut` is shared).
static bool through_shared(const Expr& e) {
    for (const Expr* at = &e; at->is_place && !at->args.empty();) {
        if (at->kind == Expr::Dereference) {
            return at->args[0]->type.form == Type::SharedReference;
        }
        if (at->kind != Expr::Member && at->kind != Expr::Index) {
            return false;
        }
        at = at->args[0].get();
    }
    return false;
}
} // namespace
bool is_meta_record(const Program& program, const Type& type) {
    if (type.form == Type::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.name == type.name && !p.const_type) {
                    return p.record_bound;
                }
            }
        }
        return false;
    }
    if (type.form != Type::Named || !program.structures) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    const auto& st = *found->second;
    return !st.c_union && !st.distinct && !st.c_opaque && !st.c_enum && !st.closure;
}
bool is_meta_enum(const Program& program, const Type& type) {
    if (type.form == Type::Parameter) {
        if (const auto* params = ActiveTypeParameters(program)) {
            for (const auto& p : *params) {
                if (p.name == type.name && !p.const_type) {
                    return p.enum_bound;
                }
            }
        }
        return false;
    }
    return program.IsConcreteEnum(type);
}
bool meta_fields_all_opt_in(const Structure& structure) {
    for (const auto& a : structure.annotations) {
        if (a.space == "meta" && a.name == "fields" && a.text && *a.text == "all") {
            return true;
        }
    }
    return false;
}
bool meta_field_visible(const Structure& structure, const Field& field,
                        const std::string& site_module) {
    return field.public_symbol || structure.module_name == site_module ||
           meta_fields_all_opt_in(structure);
}
std::vector<MetaMethodEntry> meta_collect_methods(const Program& program,
                                                  const Structure& structure,
                                                  const std::string& site_module) {
    const Structure& owner = structure.instance_of ? *structure.instance_of : structure;
    std::vector<MetaMethodEntry> out;
    for (size_t ui = 0; ui < program.units.size(); ++ui) {
        const auto& unit_ptr = program.units[ui];
        if (!unit_ptr) {
            continue;
        }
        const std::string& unit_mod = unit_ptr->module.name;
        for (const auto& f : unit_ptr->module.functions) {
            if (!f.method_type || *f.method_type != owner.type) {
                continue;
            }
            if (!f.destructor_target.empty() || f.poisoned || f.instance ||
                f.conformance_statement || f.conformance_qualifier || f.bound_interface ||
                f.dyn_interface || f.async_body || f.builtin || f.c_abi != Function::CAbi::None ||
                f.test || f.bench) {
                continue;
            }
            if (f.generics.size() != f.owner_generics) {
                continue;
            }
            if (!f.public_symbol && unit_mod != site_module) {
                continue;
            }
            const auto dot = f.name.rfind('.');
            std::string short_name = dot == std::string::npos ? f.name : f.name.substr(dot + 1);
            out.push_back({&f, ui, std::move(short_name)});
        }
    }
    return out;
}
bool meta_has_hidden(const Program& program, const Type& type, const std::string& site_module) {
    if (type.form != Type::Named || !program.structures) {
        return false;
    }
    const auto found = program.structures->find(type.name);
    if (found == program.structures->end()) {
        return false;
    }
    for (const auto& field : found->second->fields) {
        if (!meta_field_visible(*found->second, field, site_module)) {
            return true;
        }
    }
    return false;
}
uint64_t meta_field_offset(const Program& program, const Type& type, size_t field_index) {
    lowering::IrTypes types;
    std::set<std::string> open;
    const auto laid = CheckedIrShape(types, program, type, open);
    if (!laid) {
        return 0;
    }
    return lowering::FieldOffset(types, *laid, {field_index});
}
std::string const_for_bound_miss(Program& program, const GenericParam& param,
                                 const Type& field_type) {
    const std::string shown = display_diagnostic_type(program, field_type);
    if (param.copy_bound && !field_type.copyable()) {
        return "type " + shown + " does not implement Copy";
    }
    if (param.plain_bound && !PlainType(program, field_type)) {
        return "type " + shown + " does not implement Plain";
    }
    if (param.share_bound && !MarkerType(program, field_type, true)) {
        return "type " + shown + " does not implement Share";
    }
    if (param.transfer_bound && !MarkerType(program, field_type, false)) {
        return "type " + shown + " does not implement Transfer";
    }
    if (param.reload_safe_bound && !MarkerType(program, field_type, MarkerKind::kReloadSafe)) {
        return "type " + shown + " does not implement ReloadSafe";
    }
    if (param.record_bound && !is_meta_record(program, field_type)) {
        return "type " + shown + " does not implement meta::Record";
    }
    if (param.enum_bound && !is_meta_enum(program, field_type)) {
        return "type " + shown + " does not implement meta::Enum";
    }
    if (!param.linear && HoldsLinearParameter(program, field_type)) {
        return "type " + shown + " is linear, which '" + param.name + "' does not admit";
    }
    if (param.owned_bound) {
        const GenericParam* declared = field_type.form == Type::Parameter
                                           ? ScopeTypeParameter(program, field_type)
                                           : nullptr;
        if (!SatisfiesOwned(field_type, declared)) {
            return "type " + shown + " does not implement Owned";
        }
    }
    if (!param.ref && !param.fn_signature && stores_borrow(field_type)) {
        return "type " + shown + " holds a borrow, which '" + param.name +
               "' does not admit (write `<ref " + param.name + ": ...>`)";
    }
    for (size_t j = 0; j < param.interfaces.size(); ++j) {
        const auto* interface = param.interfaces[j].second;
        const auto& written =
            j < param.interface_args.size() ? param.interface_args[j] : std::vector<Type>{};
        if (!SatisfiesBound(program, field_type, interface, written)) {
            return "type " + shown + " does not implement " +
                   BoundDisplay(program, interface, written);
        }
        if (OutputIsSelf(program, interface)) {
            GenericParam one = param;
            one.interfaces = {param.interfaces[j]};
            one.interface_args.clear();
            if (j < param.interface_args.size()) {
                one.interface_args.push_back(param.interface_args[j]);
            }
            const auto output =
                project_associated(program, one, field_type, projection_type(param.type, "Output"));
            if (output.form != Type::Parameter && output != field_type) {
                std::string why = "type " + shown;
                why.append(" has ").append(BoundDisplay(program, interface, written));
                why.append(".Output = ").append(display_diagnostic_type(program, output));
                why.append(" (expected ").append(shown).append(")");
                return why;
            }
        }
    }
    return {};
}
namespace {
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
    std::string display_type(const Type& type) const {
        return display_diagnostic_type(program, type);
    }
    std::string display(const Type& type) const {
        return DisplayWithAlias(program, type);
    }
    StringUnorderedMap<Function*> functions;
    std::unordered_set<std::string> checked_closures;
    std::vector<Module*> cached_reexport_homes_;
    bool cached_reexport_homes_ready_ = false;
    const std::vector<Module*>& reexport_homes() {
        if (!cached_reexport_homes_ready_) {
            cached_reexport_homes_.push_back(&module);
            auto add_unique = [&](Module* m) {
                if (std::ranges::find(cached_reexport_homes_, m) == cached_reexport_homes_.end()) {
                    cached_reexport_homes_.push_back(m);
                }
            };
            for (const auto& [alias, index] : unit.imports) {
                add_unique(&program.units[index]->module);
                for (const auto& [sym_name, sym] : program.units[index]->imported_symbols) {
                    if (sym.reexported) {
                        add_unique(&program.units[sym.unit]->module);
                    }
                }
            }
            for (const auto& [sym_name, sym] : unit.imported_symbols) {
                add_unique(&program.units[sym.unit]->module);
            }
            cached_reexport_homes_ready_ = true;
        }
        return cached_reexport_homes_;
    }
    // D1106: a `pub(pkg)` method whose module belongs to another package than this unit's.
    bool foreign_package_only(const Function& f, const Module& home) const {
        if (!f.package_only) {
            return false;
        }
        const auto* owner = FindDeclaringUnit(program, home);
        return owner && !same_package(*owner, unit);
    }

    // D1105: a method found in `home` through a module import counts that import as used
    // (W0922), though the source may never spell its name.
    void note_import_use(const Module* home) {
        if (auto* ctx = active_body_ctx) {
            if (home && home != &module &&
                std::ranges::find(ctx->implicit_import_uses, home) ==
                    ctx->implicit_import_uses.end()) {
                ctx->implicit_import_uses.push_back(home);
            }
            return;
        }
        if (home && home != &module &&
            std::ranges::find(unit.implicit_import_uses, home) == unit.implicit_import_uses.end()) {
            unit.implicit_import_uses.push_back(home);
        }
    }
    BodySymbols symbols_{program, unit, s, scopes};
    EditorLinks links_{program, unit, s, scopes, symbols_};
    int if_form_locals = 0; // D1121: `$ifN` locals of `return if ..;` statement forms

  public:
    BodySymbols& Symbols() { return symbols_; }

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
                                      Span call_span) {
        if (!program.navigating && fn && !fn->builtin) {
            concrete_generic_calls.push_back({fn, std::move(args), use_unit, call_span});
        }
    }
    const std::vector<std::pair<const Function*, std::string>>& default_self_hits() const {
        return default_self_equated_hits;
    }

  private:
    std::vector<VoidCall> void_calls;
    ValueRequirements value_requirements;
    std::unordered_set<std::string> default_self_eq_params;
    std::vector<std::pair<const Function*, std::string>> default_self_equated_hits;
    static std::unordered_set<std::string> default_interface_self_params(const Unit& u,
                                                                         const Function& fn) {
        std::unordered_set<std::string> names;
        for (const auto& iface : u.module.interfaces) {
            for (const auto& req : iface.requirements) {
                if (req.default_template == &fn) {
                    for (const auto& gp : iface.generics) {
                        if (gp.default_type && gp.default_type->name == "Self") {
                            names.insert(gp.name);
                        }
                    }
                    return names;
                }
            }
        }
        return names;
    }
    static bool default_self_types_match(const Type& a, const Type& b,
                                         const std::unordered_set<std::string>& self_eq_params,
                                         std::vector<std::string>* matched_params = nullptr) {
        if (self_eq_params.empty()) {
            return false;
        }
        if (a == b) {
            return true;
        }
        if (a.form == Type::Parameter && b.form == Type::Parameter) {
            if (a.name == "Self" && self_eq_params.contains(b.name.str())) {
                if (matched_params) {
                    matched_params->push_back(b.name.str());
                }
                return true;
            }
            if (b.name == "Self" && self_eq_params.contains(a.name.str())) {
                if (matched_params) {
                    matched_params->push_back(a.name.str());
                }
                return true;
            }
            return false;
        }
        if (a.form != b.form || a.length != b.length) {
            return false;
        }
        if ((a.form == Type::Named || a.form == Type::Parameter) && a.name != b.name) {
            return false;
        }
        if ((a.element != nullptr) != (b.element != nullptr) ||
            (a.element &&
             !default_self_types_match(*a.element, *b.element, self_eq_params, matched_params))) {
            return false;
        }
        if ((a.error != nullptr) != (b.error != nullptr) ||
            (a.error &&
             !default_self_types_match(*a.error, *b.error, self_eq_params, matched_params))) {
            return false;
        }
        if ((a.args != nullptr) != (b.args != nullptr)) {
            return false;
        }
        if (a.args) {
            if (a.args->size() != b.args->size()) {
                return false;
            }
            for (size_t i = 0; i < a.args->size(); ++i) {
                if (!default_self_types_match((*a.args)[i].type, (*b.args)[i].type, self_eq_params,
                                              matched_params)) {
                    return false;
                }
            }
        }
        if ((a.params != nullptr) != (b.params != nullptr)) {
            return false;
        }
        if (a.params) {
            if (a.params->size() != b.params->size()) {
                return false;
            }
            for (size_t i = 0; i < a.params->size(); ++i) {
                if (!default_self_types_match((*a.params)[i], (*b.params)[i], self_eq_params,
                                              matched_params)) {
                    return false;
                }
            }
        }
        return true;
    }
    bool match_default_self_types(const Type& a, const Type& b) {
        if (default_self_eq_params.empty()) {
            return false;
        }
        std::vector<std::string> matched;
        if (!default_self_types_match(a, b, default_self_eq_params, &matched)) {
            return false;
        }
        if (current_function) {
            for (auto& pname : matched) {
                default_self_equated_hits.emplace_back(current_function, std::move(pname));
            }
        }
        return true;
    }
    bool is_self_record_ok(const Type& t) {
        if (current_function && current_function->default_body_template &&
            t.form == Type::Parameter && t.name == "Self") {
            const_cast<Function*>(current_function)->default_needs_record = true;
            return true;
        }
        return false;
    }
    bool is_self_enum_ok(const Type& t) {
        if (current_function && current_function->default_body_template &&
            t.form == Type::Parameter && t.name == "Self") {
            const_cast<Function*>(current_function)->default_needs_enum = true;
            return true;
        }
        return false;
    }
    // The `extern C let / var` binding id at the root of place `e`, or -1.
    int foreign_root(const Expr& e) const {
        const Expr* root = &e;
        while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        return root->kind == Expr::Name && symbols_.IsForeign(root->symbol) ? root->symbol
                                                                                  : -1;
    }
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
    void target_feature_declaration(const Function& f) {
        for (const auto& a : f.annotations) {
            if (a.space != "codegen" || a.name != "target_feature" || !a.text) {
                continue;
            }
            std::vector<std::string> names{*a.text};
            names.insert(names.end(), a.more_texts.begin(), a.more_texts.end());
            for (const auto& name : names) {
                if (!known_target_feature(*program.target, name)) {
                    s.fail("E0802",
                           "@codegen::target_feature: unknown feature '" + name + "' for target " +
                               std::string(program.target->name) +
                               " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                           a.span);
                }
            }
        }
        // A method meeting an interface requirement is reachable through `&dyn I` and bound
        // generics, whose calls name the requirement (no features): no guard could see it.
        // Refused like Rust's safe trait methods; the method calls a feature fn in a guard.
        const bool meets =
            f.conformance_statement || f.conformance_qualifier || !f.also_implements.empty() ||
            std::ranges::any_of(program.conformance_methods,
                                [&](const auto& entry) { return entry.second.first == &f; });
        if (meets) {
            s.fail("E0851",
                   "@codegen::target_feature on '" + f.name +
                       "', which meets an interface requirement: `&dyn` and bound-generic "
                       "calls cannot be guarded; note: keep the method plain and call a "
                       "@codegen::target_feature fn from it inside an `arch::has_feature` guard",
                   f.span);
        }
        // A Simd over 16 bytes travels in YMM / ZMM registers only with the callee's features,
        // so a caller without them passes it differently (crash). Refused until the Agni ABI
        // passes it by hidden pointer (D-H7.3, hardening-debt H7.3 abi row).
        const auto wide = [](const Type& t) { return t.simd() && simd_layout(t).size > 16; };
        bool refused = wide(f.result);
        for (const auto& p : f.parameters) {
            refused = refused || wide(p.type);
        }
        if (refused) {
            s.fail("E0901",
                   "a @codegen::target_feature fn cannot take or return a Simd over 16 bytes "
                   "by value yet; note: pass a slice or a "
                   "reference, or split into 16-byte vectors",
                   f.span);
        }
    }
    // H7.4: E0851 unless every feature `f` needs is enabled here: an `unsafe { }` block, the
    // enclosing fn's own features (with what they imply), a has_feature guard, or the profile.
    std::vector<std::string> enabled_target_features() const {
        std::vector<std::string> have;
        if (current_function) {
            have = target_feature_closure(*program.target, current_function->target_features);
            const auto inherited = target_feature_closure(
                *program.target, current_function->inherited_target_features);
            have.insert(have.end(), inherited.begin(), inherited.end());
        }
        for (const auto& guard : feature_guards) {
            const auto closure = target_feature_closure(*program.target, guard);
            have.insert(have.end(), closure.begin(), closure.end());
        }
        return have;
    }
    // H7.4 slice 2: a closure literal checked here inherits what this context enables. Sound
    // only because its body is checked right here at the literal (not when called), inside the
    // same guards, so the set it records is the one the body was checked under.
    void inherit_target_features(Function& closure) const {
        if (closure.closure) {
            closure.inherited_target_features = enabled_target_features();
        }
    }
    void target_feature_use(const Function& f, Span span, std::string_view use) {
        target_feature_need(f.target_features, f.name, span, use);
    }
    // H7.5: the E0851 rule for `features` (a fn's own list or a vendor intrinsic's tag).
    void target_feature_need(const std::vector<std::string>& features, const std::string& callee,
                             Span span, std::string_view use) {
        if (features.empty() || unsafe_depth > 0) {
            return;
        }
        const auto have = enabled_target_features();
        std::string missing;
        for (const auto& name : features) {
            if (std::ranges::find(have, name) == have.end() &&
                !program.build.target_feature(name)) {
                missing += (missing.empty() ? "" : ", ") + name;
            }
        }
        if (missing.empty()) {
            return;
        }
        std::string guard;
        for (const auto& name : features) {
            guard += (guard.empty() ? "arch::has_feature(\"" : " && arch::has_feature(\"") + name +
                     "\")";
        }
        s.fail("E0851",
               std::string(use) + " '" + callee + "' needs target features not enabled here (" +
                   missing + "); note: guard it with `if (" + guard +
                   ") { .. }`, call it from a fn with @codegen::target_feature of a superset, "
                   "raise the profile's `cpu` / `features`, or assert CPU support in "
                   "`unsafe { }`",
               span);
    }
    // H7.4: the literal names a has_feature `&&` chain proves (empty when it is no such chain).
    static void feature_guard_names(const Expr& e, std::vector<std::string>& names) {
        if (e.kind == Expr::Binary && e.text == "&&" && e.args.size() == 2) {
            feature_guard_names(*e.args[0], names);
            feature_guard_names(*e.args[1], names);
        } else if (e.kind == Expr::PointerMethod && e.text == "arch.has_feature") {
            names.push_back(e.args[0]->text);
        }
    }
    // H7.4 slice 2: the names a false condition proves: `!chain` gives the chain's names, and
    // `a || b` false makes both false (their names joined). Anything else proves nothing.
    static void feature_exit_names(const Expr& e, std::vector<std::string>& names) {
        if (e.kind == Expr::Binary && e.text == "||" && e.args.size() == 2) {
            feature_exit_names(*e.args[0], names);
            feature_exit_names(*e.args[1], names);
        } else if (e.kind == Expr::Unary && e.text == "!" && e.args.size() == 1) {
            feature_guard_names(*e.args[0], names);
        }
    }
    // H7.5 (spec 15 SIMD rule 9, D-H7.7): `x86_64::_mm_add_ps(a, b)`, a row of the generated
    // vendor table (arch_intrinsics.hpp) named through `std::arch::x86_64`, which declares only
    // the vendor vector types. Feature tags follow the E0851 rule; pointer parameters need
    // `unsafe` (E0830). Lowering replays the row's clang IR (lowering/arch.cpp).
    struct VendorRow {
        const Module& owner;
        const ArchIntrinsic& row;
    };
    std::optional<VendorRow> vendor_row(const Expr& e) {
        if (!program.check_index || e.kind != Expr::Call || e.type_args || scopes.HasLocalRoot(e.text) ||
            functions.contains(e.text)) {
            return {};
        }
        const auto selected = FindModuleMember(program, unit, e.text);
        if (!selected || selected->second.find('.') != std::string::npos) {
            return {};
        }
        for (size_t i = 0; i < arch_modules.size(); ++i) {
            if (program.check_index->Declarations().ArchOwner(i) != selected->first) {
                continue;
            }
            // An actual function in an edited module is an ordinary declaration.
            for (const auto& f : selected->first->functions) {
                if (f.name == selected->second) {
                    return {};
                }
            }
            if (const auto* row = find_arch_intrinsic(arch_modules[i].arch, selected->second)) {
                return VendorRow{*selected->first, *row};
            }
        }
        return {};
    }
    // A row's Agni spelling (`M128`, `const f32*`, `u32`, NEON `f32x4`) as a type.
    Type vendor_type(const Module& owner, std::string_view spelled, Span span) {
        bool is_const = false;
        if (spelled.starts_with("const ")) {
            is_const = true;
            spelled.remove_prefix(6);
        }
        const bool pointer = spelled.ends_with('*');
        if (pointer) {
            spelled.remove_suffix(1);
        }
        Type t{std::string(spelled)};
        if (spelled.starts_with('M')) {
            const auto spec = std::find_if(arch_vectors.begin(), arch_vectors.end(),
                                           [&](const auto& v) { return v.name == spelled; });
            const auto decl = std::find_if(owner.structures.begin(), owner.structures.end(),
                                           [&](const auto& d) { return d.name == spelled; });
            const auto repr =
                spec == arch_vectors.end() ? std::nullopt : SimdAlias(std::string(spec->repr));
            if (!repr || decl == owner.structures.end() || !decl->public_symbol ||
                !decl->distinct || decl->poisoned || decl->fields.size() != 1 ||
                decl->fields.front().type !=
                    Type::simd_of(canonical_type(repr->first), repr->second)) {
                s.fail("E0801",
                       "missing or invalid shipped vendor vector '" + std::string(spelled) + "'",
                       span);
            }
            t = decl->type;
        } else if (const auto alias = SimdAlias(std::string(spelled))) {
            t = Type::simd_of(canonical_type(alias->first), alias->second); // D-C394
        }
        return pointer ? Type::compose(is_const ? Type::ConstPointer : Type::Pointer, t) : t;
    }
    // H7.5 slice 4 (D-C395): an immediate operand (`_mm_shuffle_ps(a, b, 0x1B)`, NEON
    // `vgetq_lane_s32(v, 3)`) is a constant expression of a value clang accepts, else E0852;
    // lowering bakes it into a per-value thunk.
    void vendor_immediate(const ArchIntrinsic& row, const std::string& name, size_t index,
                          const Expr& arg) {
        const bool known =
            arg.constant && *arg.constant >= -(Wide(1) << 40) && *arg.constant <= (Wide(1) << 40);
        if (known && arch_immediate_body(row, static_cast<long long>(*arg.constant))) {
            return;
        }
        s.fail("E0852",
               name + " argument " + std::to_string(index + 1) + " is an immediate: " +
                   (arg.constant ? std::string("this value is not accepted")
                                 : std::string("it must be a constant expression")) +
                   " (accepted: " + arch_immediate_values(row) + ")",
               arg.span);
    }
    bool vendor_intrinsic(E& e) {
        const auto selected = vendor_row(*e);
        if (!selected) {
            return false;
        }
        const auto* row = &selected->row;
        const std::string arch(row->arch); // the vendor module, set per table
        const std::string name = arch + "::" + std::string(row->name);
        if (std::string_view{program.target->arch} != arch) {
            s.fail("E0802",
                   "std::arch::" + name + " needs " +
                       (arch == "x86_64" ? "an x86-64" : "an AArch64") + " target (this is " +
                       std::string(program.target->name) +
                       "); note: guard the module use with "
                       "a target condition",
                   e->span);
        }

        const auto params = split_arch_list(row->params);
        if (e->args.size() != params.size()) {
            s.fail("E0127",
                   name + " takes " + std::to_string(params.size()) + " argument(s) (" +
                       std::string(row->params) + ")",
                   e->span);
        }
        bool pointer_taking = false;
        for (size_t i = 0; i < e->args.size() && i < params.size(); ++i) {
            const Type want = vendor_type(selected->owner, params[i], e->span);
            pointer_taking = pointer_taking || want.pointer();
            expression(e->args[i], want);
            if (static_cast<int>(i) == row->imm) {
                vendor_immediate(*row, name, i, *e->args[i]);
            }
        }
        if (pointer_taking && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "call to pointer-taking vendor intrinsic '" + name +
                    "' requires an `unsafe { }` block (the pointer must cover the bytes it "
                    "reads or writes)",
                e->span);
        }
        std::vector<std::string> features;
        for (const auto feature : split_arch_list(row->features)) {
            features.emplace_back(feature);
        }
        target_feature_need(features, name, e->span, "call to");
        e->kind = Expr::PointerMethod;
        e->text = "arch.vendor." + std::string(row->name);
        e->type = vendor_type(selected->owner, row->result, e->span);
        e->is_place = false;
        return true;
    }
    // H7.8 (D-H7.11): `fast::sin(x)` through `std::math::fast`, a compiler builtin
    // over `f32` / `Simd<f32, N>` (lowering/math_fast.cpp: inline polynomial IR, plain IEEE
    // mul / add, no FMA, so a lane equals the scalar result bit for bit).
    const FastMathRole* fast_math_role(const Expr& e) {
        const auto* fast_owner = program.check_index
                                     ? program.check_index->Declarations().FastMathOwner()
                                     : nullptr;
        if (!fast_owner || e.kind != Expr::Call || e.type_args || scopes.HasLocalRoot(e.text) ||
            functions.contains(e.text)) {
            return nullptr;
        }
        const auto selected = FindModuleMember(program, unit, e.text);
        if (!selected || selected->first != fast_owner) {
            return nullptr;
        }
        // A declaration in an editor overlay takes precedence over the table.
        for (const auto& f : selected->first->functions) {
            if (f.name == selected->second) {
                return nullptr;
            }
        }
        const auto row = std::ranges::find(fast_math_roles, selected->second, &FastMathRole::name);
        return row == fast_math_roles.end() ? nullptr : &*row;
    }
    static bool fast_math_operand(const Type& t) {
        return t == Type{"f32"} || (t.simd() && *t.element == Type{"f32"});
    }
    // The operand type a fast call works in: the first argument's Simd<f32, N> hint, else f32
    // (an unsuffixed literal is f32 here).
    Type fast_math_type(const E& e) {
        if (!e->args.empty()) {
            if (const auto h = hint(e->args[0]); h && fast_math_operand(simd_receiver(*h))) {
                return simd_receiver(*h);
            }
        }
        return Type{"f32"};
    }
    bool fast_math_call(E& e) {
        const auto* row = fast_math_role(*e);
        if (!row) {
            return false;
        }
        const size_t arity = row->arity;
        const std::string op(row->name);
        const Type t = fast_math_type(e);
        if (e->args.size() != arity) {
            s.fail("E0127",
                   "fast::" + op + " takes " + (arity == 1 ? "one" : "two") +
                       " f32 / Simd<f32, N> argument" + (arity == 1 ? "" : "s of one type"),
                   e->span);
        }
        for (auto& arg : e->args) {
            expression(arg, t);
            dereference(arg);
            if (!fast_math_operand(arg->type) || !(arg->type == t)) {
                s.fail("E0102",
                       "fast::" + op + " expects " + display_type(t) +
                           " (f32 or Simd<f32, N>), found " + display_type(arg->type),
                       arg->span);
            }
        }
        e->kind = Expr::PointerMethod;
        e->type = op == "sin_cos" ? MakeTuple(program, &unit, {t, t}, e->span) : t;
        e->cast_type = t;
        e->is_place = false;
        e->text = "fast." + op;
        return true;
    }
    // H7.4 (spec 15 SIMD rule 8): `arch::has_feature("name")`, a literal name the target's table
    // knows (E0802); lowering folds profile features and reads the detected word otherwise.
    void has_feature_call(E& e) {
        const bool wrong_count = e->type_args || e->args.size() != 1;
        if (wrong_count || e->args[0]->kind != Expr::Integer ||
            e->args[0]->literal != Expr::Literal::Text) {
            s.fail(wrong_count ? "E0127" : "E0102",
                   "arch::has_feature takes one feature name text literal "
                   "(`arch::has_feature(\"avx2\")`)",
                   e->span);
        }
        const auto& name = e->args[0]->text;
        if (!known_target_feature(*program.target, name)) {
            s.fail("E0802",
                   "arch::has_feature: unknown feature '" + name + "' for target " +
                       std::string(program.target->name) +
                       " (names are LLVM's: `avx2`, `fma`, `neon`, ..)",
                   e->args[0]->span);
        }
        // A name the profile lacks and the runtime cannot detect would fold to false: refuse.
        if (!program.build.target_feature(name) && runtime_feature_bit(*program.target, name) < 0) {
            s.fail("E0802",
                   "arch::has_feature: feature '" + name + "' cannot be detected at run time on " +
                       std::string(program.target->name) +
                       "; note: enable it in the profile's `cpu` / `features` instead",
                   e->args[0]->span);
        }
        expression(e->args[0], StringViewType(program, s, e->span));
        e->kind = Expr::PointerMethod;
        e->text = "arch.has_feature";
        e->type = Type{"bool"};
        e->is_place = false;
    }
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
    void raw_value_check(Expr& e) {
        if (place_operands.contains(&e)) {
            return;
        }
        const Expr* root = &e;
        while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
               !root->args[0]->type.reference()) {
            root = root->args[0].get();
        }
        if (root->kind != Expr::Dereference || !root->args[0]->type.pointer()) {
            return;
        }
        e.raw_value_read = true;
        if (stores_borrow(e.type)) {
            s.fail("E0102",
                   "`*p` copies `" + display_type(e.type) +
                       "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                       "be read by value; reborrow a field with `&(*p).f` instead",
                   e.span);
        }
    }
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
    void record_partial_move(const Expr& moved) {
        if (!current_function || moved.kind != Expr::Member ||
            !(moved.type.needs_cleanup() || TypeMentionsParameter(moved.type))) {
            return;
        }
        std::vector<size_t> path;
        const Expr* at = &moved;
        for (; at->kind == Expr::Member; at = at->args[0].get()) {
            path.push_back(at->field_indices[0]);
        }
        if (at->kind != Expr::Name && at->kind != Expr::Temporary) {
            return;
        }
        if (at->symbol < 0 || !at->link_name.empty()) {
            return;
        }
        std::reverse(path.begin(), path.end());
        auto& moves = current_function->partial_moves;
        std::pair<int, std::vector<size_t>> entry{at->symbol, std::move(path)};
        auto place = std::lower_bound(moves.begin(), moves.end(), entry);
        if (place == moves.end() || *place != entry) {
            moves.insert(place, std::move(entry));
        }
    }
    Enumeration* enum_named(const std::string& name, Span span,
                            std::shared_ptr<const TypeArguments> args = nullptr) {
        Module* target = &module;
        auto member = name;
        if (auto selected = FindModuleMember(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return nullptr;
        }
        if (FindAlias(*target, member)) {
            // `Alias.variant` qualifies through the alias like any other type use; a generic
            // alias takes the path's args (`OptA<u8>.some`, D477).
            Type written{name};
            written.args = std::move(args);
            auto type = ResolveType(program, unit, written, span);
            auto aliased = program.enumerations->find(type.name);
            return aliased == program.enumerations->end() ? nullptr : aliased->second;
        }
        auto found = program.enumerations->find(target->name + '.' + member);
        if (found == program.enumerations->end()) {
            return nullptr;
        }
        if (target != &module && !found->second->public_symbol) {
            s.fail(diagnostic_rules::with_subject(
                s, "E0111", "enum '" + name + "' is private to module " + target->name, span,
                PrivateDeclaration{target->name, found->second->name, found->second->span}));
        }
        RequireVisibleMember(program, unit, *target, member, name, span);
        if (found->second->poisoned) {
            throw Poisoned{};
        }
        return found->second;
    }
    std::optional<std::pair<Enumeration*, size_t>> variant_named(const std::string& name, Span span,
                                                                 ExpectedType expected = {},
                                                                 const Expr* path = nullptr) {
        auto dot = name.find_last_of('.');
        if (dot == std::string::npos) {
            return {};
        }
        Enumeration* enumeration = nullptr;
        if (dot == 0) {
            if (expected && expected->traits && expected->traits->enumeration) {
                enumeration = program.enumerations->at(expected->name);
            }
            if (!enumeration) {
                s.fail("E0102", "a contextual enum variant requires an expected enum type", span);
            }
        } else {
            enumeration = enum_named(name.substr(0, dot), span,
                                     path && path->type_args_on_type ? path->type_args : nullptr);
        }
        if (!enumeration) {
            return {};
        }
        if (!enumeration->generics.empty()) {
            // R4c c5 (D472): `Opt<u8>.some` names the instance; a bare `Opt.some` takes the
            // expected instance of the template (a let annotation, parameter, match scrutinee).
            if (path && path->type_args && path->type_args_on_type) {
                Type written{name.substr(0, dot)};
                written.args = path->type_args;
                auto instance = ResolveType(program, unit, written, span);
                enumeration = program.enumerations->at(instance.name);
            } else if (auto e = expected ? program.enumerations->find(expected->name)
                                         : program.enumerations->end();
                       e != program.enumerations->end() && e->second->instance_of == enumeration) {
                enumeration = e->second;
            } else {
                s.fail("E0102",
                       "generic enum '" + name.substr(0, dot) +
                           "' needs type arguments here: write " + name.substr(0, dot) + "<..>." +
                           name.substr(dot + 1) + " or give an expected type",
                       span);
            }
        }
        auto tag = name.substr(dot + 1);
        for (size_t i = 0; i < enumeration->variants.size(); ++i) {
            const auto& variant = enumeration->variants[i];
            if (variant.name == tag && variant.inactive) {
                // H5.4b (D-H5.11): unresolved in this configuration; say what activates it.
                std::string message = "enum variant '";
                message.append(tag).append("' is inactive in this configuration (needs");
                for (const auto& condition : variant.target_conditions) {
                    message.append(" ").append(TargetAnnotationText(condition));
                }
                message.append(")");
                s.fail("E0100", message, span);
            }
            if (variant.name == tag) {
                return std::pair{enumeration, i};
            }
        }
        ProbeVariant(program, unit, *enumeration, tag);
        s.fail("E0100", "unknown enum variant '" + tag + "'", span);
    }
    std::pair<const Field*, size_t> variant_field(const Enumeration& enumeration, size_t variant,
                                                  const std::string& name, Span span) {
        const auto& fields = enumeration.variants[variant].fields;
        for (size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == name) {
                if (!fields[i].public_symbol && enumeration.module_name != module.name) {
                    s.fail("E0111", "enum payload field '" + name + "' is private", span);
                }
                return {&fields[i], i};
            }
        }
        s.fail("E0100", "unknown enum payload field '" + name + "'", span);
    }
    std::vector<MatchArm::FieldTest::Range>
    validate_subpattern_values(const Type& type, std::vector<MatchValuePattern>& values) {
        if (!type.integer() && !type.character()) {
            s.fail("E0102",
                   "literal and range patterns need an integer or char, found " +
                       display_type(type),
                   values.front().span);
        }
        std::vector<MatchArm::FieldTest::Range> ranges;
        ranges.reserve(values.size());
        for (auto& pattern : values) {
            auto bound = [&](E& value) {
                expression(value, type);
                return PatternConstant(program, s, type, *value);
            };
            const Wide low = bound(pattern.low);
            const Wide high = pattern.high ? bound(pattern.high) : low;
            ranges.push_back(SubpatternRange(s, pattern, low, high));
        }
        return ranges;
    }
    void check_match_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                                bool borrowed, Type::Form ref_form, const std::vector<size_t>& path,
                                bool& refutable, std::vector<std::string>& out_bindings) {
        switch (pat.kind) {
        case MatchPattern::Kind::Wildcard:
            if (!borrowed) {
                if (expected_type.contains_linear()) {
                    FailUnconsumed(program, s, expected_type, "a linear value cannot be bound to `_`",
                                    pat.span);
                }
                if (expected_type.contains_result()) {
                    s.fail("E0301",
                           "a nested result must be bound and handled or explicitly discarded",
                           pat.span);
                }
                if (MayNeedDrop(expected_type)) {
                    arm.drop_paths.emplace_back(path, expected_type);
                }
            }
            return;
        case MatchPattern::Kind::Binding: {
            const Type binding_type =
                borrowed ? Type::compose(ref_form, expected_type) : expected_type;
            ChargeValueResults(program, s, binding_type, pat.span);
            out_bindings.push_back(pat.name);
            arm.field_paths.push_back(path);
            arm.types.push_back(binding_type);
            arm.symbols.push_back(symbols_.Bind(pat.name, binding_type, false, pat.span));
            return;
        }
        case MatchPattern::Kind::Bool:
            if (expected_type != Type{"bool"}) {
                s.fail("E0102",
                       "boolean pattern cannot match a '" + display_type(expected_type) + "' value",
                       pat.span);
            }
            refutable = true;
            arm.field_tests.push_back({path, {}, expected_type, true, pat.bool_val, pat.span});
            return;
        case MatchPattern::Kind::Value: {
            refutable = true;
            auto ranges = validate_subpattern_values(expected_type, pat.values);
            arm.field_tests.push_back(
                {path, std::move(ranges), expected_type, false, false, pat.span});
            return;
        }
        case MatchPattern::Kind::Tuple: {
            const Structure* tup = TupleStructure(program, expected_type);
            if (!tup) {
                s.fail("E0102",
                       "tuple pattern requires a tuple value, found " + display_type(expected_type),
                       pat.span);
            }
            const bool arity_ok =
                pat.rest ? (tup->fields.size() >= pat.arity) : (tup->fields.size() == pat.arity);
            if (!arity_ok) {
                s.fail("E0102",
                       "tuple pattern has " + std::to_string(pat.arity) +
                           (pat.rest ? "+ elements" : " elements") + ", but the tuple has " +
                           std::to_string(tup->fields.size()),
                       pat.span);
            }
            std::vector<bool> listed(tup->fields.size(), false);
            for (const auto& entry : pat.entries) {
                const size_t idx = std::stoul(entry.key);
                listed[idx] = true;
                auto next_path = path;
                next_path.push_back(idx);
                check_match_subpattern(arm, *entry.sub, tup->fields[idx].type, borrowed, ref_form,
                                       next_path, refutable, out_bindings);
            }
            for (size_t i = 0; i < tup->fields.size() && !borrowed; ++i) {
                if (listed[i]) {
                    continue;
                }
                const auto& f = tup->fields[i];
                if (f.type.contains_linear()) {
                    FailUnconsumed(program, s, f.type, "`..` cannot drop a linear tuple element; bind it",
                                    pat.span);
                }
                if (f.type.contains_result()) {
                    s.fail("E0301", "`..` cannot drop a tuple element holding a result; bind it",
                           pat.span);
                }
                if (MayNeedDrop(f.type)) {
                    auto drop_path = path;
                    drop_path.push_back(i);
                    arm.drop_paths.emplace_back(std::move(drop_path), f.type);
                }
            }
            return;
        }
        case MatchPattern::Kind::Struct: {
            const auto found = expected_type.form == Type::Named && expected_type.traits &&
                                       !expected_type.traits->enumeration
                                   ? program.structures->find(expected_type.name)
                                   : program.structures->end();
            if (found == program.structures->end() || found->second->tuple) {
                s.fail("E0102",
                       "struct pattern requires a struct value, found " +
                           display_type(expected_type),
                       pat.span);
            }
            const Structure& structure = *found->second;
            if (pat.struct_type) {
                const Structure& base = structure.instance_of ? *structure.instance_of : structure;
                if (const auto info = FindDeprecation(base.annotations)) {
                    EmitDeprecationWarning(program, unit, s, pat.span, base.name, *info, &base);
                }
            }
            if (pat.struct_type) {
                std::string_view written = pat.struct_type->name.str();
                if (const auto cut = written.find_last_of(":."); cut != std::string_view::npos) {
                    written.remove_prefix(cut + 1);
                }
                bool same = written == structure.name;
                if (same && pat.struct_type->args) {
                    same = ResolveLocalType(program, unit, scopes, *pat.struct_type, pat.span).name == expected_type.name;
                }
                if (!same) {
                    s.fail("E0102",
                           "this pattern matches '" + pat.struct_type->name.str() +
                               "', but the value is " + display_type(expected_type),
                           pat.span);
                }
            }
            const bool foreign = structure.module_name != module.name;
            if (!borrowed && foreign && (structure.linear || expected_type.traits->linear_root)) {
                FailForeignDestructure(program, s,
                    expected_type,
                    "a linear struct can be destructured only in its defining module", pat.span);
            }
            if (!borrowed && foreign && structure.has_destructor()) {
                s.fail("E0206",
                       "destructuring '" + structure.name +
                           "' would skip its destructor; only its defining module may",
                       pat.span);
            }
            std::vector<bool> listed(structure.fields.size(), false);
            for (const auto& entry : pat.entries) {
                const auto it = std::ranges::find_if(
                    structure.fields, [&](const Field& f) { return f.name == entry.key; });
                if (it == structure.fields.end()) {
                    s.fail("E0102",
                           "struct '" + structure.name + "' has no field '" + entry.key + '\'',
                           entry.span);
                }
                const size_t idx = static_cast<size_t>(it - structure.fields.begin());
                if (foreign && (!it->public_symbol ||
                                PackageHidden(program, unit, *it, structure.module_name))) {
                    s.fail("E0111",
                           "field '" + entry.key + "' is private to module " +
                               structure.module_name,
                           entry.span);
                }
                if (listed[idx]) {
                    s.fail("E0102", "field '" + entry.key + "' is listed twice", entry.span);
                }
                WarnFieldDeprecated(program, unit, s, structure, idx, entry.span);
                if (entry.sub->kind != MatchPattern::Kind::Binding ||
                    entry.sub->name != entry.key) {
                    if (const auto* owner = FindUnitByModule(program, structure.module_name)) {
                        IndexLink(program, s, entry.span, describe(*owner, structure, *it));
                    }
                }
                listed[idx] = true;
                auto next_path = path;
                next_path.push_back(idx);
                check_match_subpattern(arm, *entry.sub, it->type, borrowed, ref_form, next_path,
                                       refutable, out_bindings);
            }
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                if (listed[i]) {
                    continue;
                }
                const auto& f = structure.fields[i];
                if (!pat.rest) {
                    s.fail("E0102",
                           "the pattern does not list field '" + f.name + "' of '" +
                               structure.name + "'; bind it or end with `..`",
                           pat.span);
                }
                if (!borrowed && f.type.contains_linear()) {
                    FailUnconsumed(program, s, f.type, "`..` cannot drop the linear field; bind it", pat.span);
                }
                if (!borrowed && f.type.contains_result()) {
                    s.fail("E0301", "`..` cannot drop a field holding a result; bind it", pat.span);
                }
                if (!borrowed && MayNeedDrop(f.type)) {
                    auto drop_path = path;
                    drop_path.push_back(i);
                    arm.drop_paths.emplace_back(std::move(drop_path), f.type);
                }
            }
            return;
        }
        case MatchPattern::Kind::Variant:
            check_variant_subpattern(arm, pat, expected_type, borrowed, ref_form, path, refutable,
                                     out_bindings);
            return;
        }
    }
    // A variant sub-pattern (`.v`, `.v { f: p }`, `ok(p)`, `err(p)`): a tag test at `path`, then
    // its payload fields as sub-patterns below `path + [match_variant_step | v, field]`. The
    // rules of a variant arm apply (result form, destructor E0206, omitted payload fields).
    void check_variant_subpattern(MatchArm& arm, MatchPattern& pat, const Type& expected_type,
                                  bool borrowed, Type::Form ref_form,
                                  const std::vector<size_t>& path, bool& refutable,
                                  std::vector<std::string>& out_bindings) {
        const bool positional = pat.name.front() != '.';
        const std::string written = positional ? '.' + pat.name : pat.name;
        refutable = true;
        if (const auto* d = DistinctStructure(program, expected_type); d && d->c_enum) {
            // An open c enum element matches its raw value (a `_` arm stays required: E0310).
            const auto [_, member] = c_enum_member(written, expected_type);
            if (!member || positional || !pat.entries.empty()) {
                s.fail("E0100",
                       "c enum '" + d->name + "' has no constant '" + written.substr(1) + "'",
                       pat.span);
            }
            pat.values.clear();
            MatchValuePattern value;
            value.span = pat.span;
            value.low = c_enum_literal(*member, pat.span);
            pat.values.push_back(std::move(value));
            auto ranges = validate_subpattern_values(d->fields[0].type, pat.values);
            arm.field_tests.push_back(
                {path, std::move(ranges), d->fields[0].type, false, false, pat.span});
            return;
        }
        if (!expected_type.traits || !expected_type.traits->enumeration ||
            expected_type.form == Type::Optional) {
            s.fail("E0102",
                   "variant pattern '" + written.substr(1) + "' requires an enum value, found " +
                       display_type(expected_type),
                   pat.span);
        }
        if ((expected_type.form == Type::Result) != positional) {
            s.fail("E0102", "result patterns use ok(...) / err(...); enum patterns use .variant",
                   pat.span);
        }
        const auto variant = variant_named(written, pat.span, expected_type);
        const Enumeration& enumeration = *variant->first;
        const size_t index = variant->second;
        WarnVariantDeprecated(program, unit, s, enumeration, index, pat.span);
        links_.IndexVariant(written, pat.span, enumeration, index);
        if (!borrowed && enumeration.has_destructor()) {
            s.fail("E0206",
                   "cannot match '" + enumeration.name +
                       "' by value: it has a custom destructor (match a borrow instead)",
                   pat.span);
        }
        const auto& payload = enumeration.variants[index].fields;
        if (positional && pat.entries.size() != payload.size()) {
            s.fail("E0102", "result pattern payload count does not match its variant", pat.span);
        }
        arm.field_tests.push_back({path, {}, expected_type, false, false, pat.span, true, index});
        std::vector<bool> listed(payload.size(), false);
        for (const auto& entry : pat.entries) {
            const auto [field, at] = variant_field(enumeration, index, entry.key, entry.span);
            if (listed[at]) {
                s.fail("E0101", "duplicate payload field in match pattern", entry.span);
            }
            listed[at] = true;
            auto next_path = path;
            next_path.push_back(MatchArm::match_variant_step | index);
            next_path.push_back(at);
            check_match_subpattern(arm, *entry.sub, field->type, borrowed, ref_form, next_path,
                                   refutable, out_bindings);
        }
        for (size_t i = 0; i < payload.size() && !borrowed; ++i) {
            if (listed[i]) {
                continue;
            }
            if (payload[i].type.contains_result()) {
                s.fail("E0301",
                       "a result-bearing payload field cannot be omitted from a match pattern",
                       pat.span);
            }
            if (payload[i].type.contains_linear()) {
                FailUnconsumed(program, s, payload[i].type,
                                "a linear payload field cannot be omitted from a match pattern",
                                pat.span);
            }
            if (MayNeedDrop(payload[i].type)) {
                auto drop_path = path;
                drop_path.push_back(MatchArm::match_variant_step | index);
                drop_path.push_back(i);
                arm.drop_paths.emplace_back(std::move(drop_path), payload[i].type);
            }
        }
    }
    void check_struct_match(Expr& e, const Type& type, bool borrowed, std::optional<Type> expected,
                            bool statement_context) {
        bool covered = false; // an irrefutable arm seen: later arms are unreachable (E0311)
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        const Type::Form ref_form = e.args[0]->type.form;
        const exhaustive::Space space(program);
        std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
        for (auto& arm : e.arms) {
            if (covered) {
                s.fail("E0311", "a match arm after an exhaustive pattern is unreachable",
                       arm->span);
            }
            scopes.Push();
            arm->field_paths.clear();
            arm->field_tests.clear();
            arm->drop_paths.clear();
            arm->symbols.clear();
            arm->types.clear();
            if (arm->wildcard) {
                if (!borrowed) {
                    if (type.contains_result()) {
                        s.fail("E0301",
                               "a catch-all cannot silently discard a result; bind and handle it",
                               arm->span);
                    } else if (type.contains_linear()) {
                        FailUnconsumed(program, s, type, "a catch-all cannot drop a linear value; bind it",
                                        arm->span);
                    }
                }
                if (!arm->guard) {
                    covered = true;
                    rows.push_back({exhaustive::Pat{}});
                }
            } else if (arm->is_struct_pattern && arm->pattern) {
                bool refutable = false;
                std::vector<std::string> leaf_bindings;
                check_match_subpattern(*arm, *arm->pattern, type, borrowed, ref_form, {}, refutable,
                                       leaf_bindings);
                arm->bindings = std::move(leaf_bindings);
                if (!arm->guard) {
                    covered = covered || !refutable;
                    rows.push_back({space.Lower(*arm->pattern, type)});
                }
            } else {
                s.fail("E0102",
                       "a " + display_type(type) + " match expects a tuple, struct, or `_` pattern",
                       arm->span);
            }
            match_guard(*arm);
            match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
            scopes.Pop();
        }
        if (!covered) {
            if (const auto witness = space.Missing(rows, std::span(&type, 1))) {
                s.fail("E0310",
                       "match on '" + display_type(type) + "' is not exhaustive (missing `" +
                           witness->front() + "`); add the missing arm or a `_` arm",
                       e.span);
            }
        }
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
    }
    // D1107: `if c { a } else { b }` (parser if_expression, text "if") is a value match on the
    // bool c: the then arm matches 1 (true), the else arm is the catch-all. Arms follow the value
    // match rules (match_arm_body): one common type, `never` / leaving arms join any type.
    void check_if_expression(Expr& e, std::optional<Type> expected) {
        e.statement_match = false;
        expression(e.args[0], Type{"bool"});
        if (e.args[0]->type != Type{"bool"}) {
            s.fail("E0102",
                   "an `if` condition must be 'bool', found '" + display_type(e.args[0]->type) +
                       "'",
                   e.args[0]->span);
        }
        auto& then = *e.arms[0];
        then.values.clear(); // a generic instance re-checks a clone that has it
        {
            MatchArm::ValuePattern truth;
            truth.span = then.span;
            truth.low = make_expr();
            truth.low->kind = Expr::Integer;
            truth.low->text = "1";
            truth.low->span = then.span;
            truth.low->type = Type{"bool"};
            truth.low->constant = Wide{1};
            then.values.push_back(std::move(truth));
        }
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        const bool outer_form = std::exchange(if_statement_form_needed, false);
        const size_t forms = statement_forms.size();
        for (auto& arm : e.arms) {
            scopes.Push();
            match_arm_body(*arm, common, false, all_return, true);
            scopes.Pop();
        }
        // An arm whose value is a statement-form `if` (`else if ..`), or an `if` whose arms all
        // leave (`else if b { return 1; } else { return 2; }`), makes this one take it too.
        const bool nested = std::ranges::any_of(e.arms, [&](const auto& arm) {
            return arm->expr &&
                   ((if_form(*arm->expr) && arm->expr->terminates) ||
                    std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(forms),
                              statement_forms.end(), arm->expr.get()) != statement_forms.end());
        });
        if_arms_done(e, common, all_return,
                     std::exchange(if_statement_form_needed, outer_form) || nested);
    }
    // The end of an `if` expression's check: its type, and its statement form if it needs one.
    void if_arms_done(Expr& e, const std::optional<Type>& common, bool all_return, bool form) {
        if (all_return && !common) {
            // D1119: no arm gives a value and none is expected, so the `if` has no type.
            s.fail("E0102",
                   "every arm of this `if` expression leaves (`return` / `break` / a panic), so "
                   "it has no value; write it as an `if (..) { .. } else { .. }` statement",
                   e.span);
        }
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
        if (form) {
            statement_forms.push_back(&e);
        }
    }
    // D1120: `if let name = optional { a } else { b }` (parser if_expression: text "if let",
    // the then arm's one binding and no pattern) binds the payload like the `if let`
    // statement (spec l.263: a borrowed scrutinee binds `&T` / `&mut T`). It always takes the
    // statement form (`Stmt::IfLet` assigning the value).
    static bool if_let_name(const Expr& e) {
        if (e.kind != Expr::Match || e.text != "if let" || e.arms.size() != 2) {
            return false;
        }
        const auto& then = *e.arms[0];
        return then.bindings.size() == 1 && !then.pattern && !then.is_struct_pattern &&
               then.variant.empty() && then.values.empty() && !then.wildcard;
    }
    void check_if_let_name(Expr& e, std::optional<Type> expected) {
        e.statement_match = false;
        expression(e.args[0]);
        const auto& scrutinee = e.args[0]->type;
        const bool borrowed = scrutinee.reference() && scrutinee.element->form == Type::Optional;
        if (scrutinee.form != Type::Optional && !borrowed) {
            s.fail("E0102",
                   "`if let " + e.arms[0]->bindings[0] +
                       " = ..` requires an optional scrutinee, found '" + display_type(scrutinee) +
                       "'",
                   e.args[0]->span);
        }
        const Type payload = borrowed ? Type::compose(scrutinee.form, *scrutinee.element->element)
                                      : *scrutinee.element;
        ChargeValueResults(program, s, payload, e.span);
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        const bool outer_form = std::exchange(if_statement_form_needed, false);
        auto& then = *e.arms[0];
        scopes.Push();
        then.symbols = {symbols_.Bind(then.bindings[0], payload, false, then.span)};
        then.types = {payload};
        match_arm_body(then, common, false, all_return, true);
        scopes.Pop();
        scopes.Push();
        match_arm_body(*e.arms[1], common, false, all_return, true);
        scopes.Pop();
        if_statement_form_needed = outer_form;
        if_arms_done(e, common, all_return, true);
    }
    E local_name(const std::string& name, int symbol, const Type& type, Span span) const {
        auto e = make_expr();
        e->kind = Expr::Name;
        e->text = name;
        e->symbol = symbol;
        e->type = type;
        e->span = span;
        e->is_place = true;
        e->mutable_place = true;
        return e;
    }
    // What each arm of a statement-form `if` does with its value.
    struct ArmTarget {
        enum Kind { Assign, Discard } kind;
        std::string name;
        int symbol = -1;
        Type type;
    };
    static bool if_form(const Expr& e) {
        return e.kind == Expr::Match && (e.text == "if" || e.text == "if let") &&
               e.arms.size() == 2;
    }
    // An arm's statements followed by what it does with its value (a never call stays a call).
    S arm_block(MatchArm& arm, const ArmTarget& target) {
        auto block = make_stmt();
        block->kind = Stmt::Block;
        block->span = arm.span;
        if (arm.body) {
            for (auto& st : arm.body->statements) {
                block->statements.push_back(std::move(st));
            }
        }
        if (arm.expr) {
            E value = std::move(arm.expr);
            const Span span = value->span;
            if (if_form(*value)) {
                block->statements.push_back(if_statement(*value, target));
            } else if (arm.terminates || target.kind == ArmTarget::Discard) {
                auto st = make_stmt();
                st->kind = arm.terminates ? Stmt::Expression : Stmt::Discard;
                st->span = span;
                st->expr = std::move(value);
                block->statements.push_back(std::move(st));
            } else {
                auto st = make_stmt();
                st->kind = Stmt::Assign;
                st->op = "=";
                st->span = span;
                st->type = target.type;
                st->place = local_name(target.name, target.symbol, target.type, span);
                st->expr = std::move(value);
                block->statements.push_back(std::move(st));
            }
        }
        return block;
    }
    // D1121: the statement form of the checked `if` expression `e`: an `if` / `if let`
    // statement (a `match` statement for an `if let` pattern) whose arms run their statements
    // and then assign or discard their value; an `else if` value nests the same way.
    S if_statement(Expr& e, const ArmTarget& target) {
        std::erase(statement_forms, &e);
        auto st = make_stmt();
        st->span = e.span;
        auto& then = *e.arms[0];
        auto& otherwise = *e.arms[1];
        if (e.text == "if") {
            st->kind = Stmt::If;
            st->condition = std::move(e.args[0]);
            st->body = arm_block(then, target);
            st->otherwise = arm_block(otherwise, target);
            return st;
        }
        if (if_let_name(e)) {
            st->kind = Stmt::IfLet;
            st->name = then.bindings[0];
            st->symbol = then.symbols[0];
            st->type = then.types[0];
            st->condition = std::move(e.args[0]);
            st->body = arm_block(then, target);
            st->otherwise = arm_block(otherwise, target);
            return st;
        }
        auto match = make_expr();
        match->kind = Expr::Match;
        match->span = e.span;
        match->type = Type{"void"};
        match->statement_match = true;
        match->args = std::move(e.args);
        for (auto& arm : e.arms) {
            arm->body = arm_block(*arm, target);
            arm->terminates = false;
        }
        match->arms = std::move(e.arms);
        st->kind = Stmt::Match;
        st->if_let_pattern = true;
        st->expr = std::move(match);
        return st;
    }
    // D1125: what the statement evaluates before a hoisted `if` must not observe its arms or
    // be observed by them: constants, reads of immutable locals (not through a `&mut` or a raw
    // pointer), member paths of those, and borrows of a local path (an address only).
    static bool inert_path(const Expr& e) {
        if (e.kind == Expr::Name) {
            return true;
        }
        return e.kind == Expr::Member && !e.args.empty() &&
               e.args[0]->type.form != Type::MutableReference && !e.args[0]->type.pointer() &&
               inert_path(*e.args[0]);
    }
    static bool inert_operand(const Expr& e) {
        switch (e.kind) {
        case Expr::Integer:
        case Expr::Float:
        case Expr::Boolean:
        case Expr::Null:
            return true;
        case Expr::Name:
            return !e.is_place || !e.mutable_place;
        case Expr::Member:
            return inert_path(e) && inert_operand(*e.args[0]);
        case Expr::Borrow:
            return !e.args.empty() && inert_path(*e.args[0]);
        default:
            return static_cast<bool>(e.constant);
        }
    }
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
    size_t if_statement_form(Stmt& block, size_t i, size_t mark) {
        Stmt& child = *block.statements[i];
        const auto registered = [&](const Expr* e) {
            return e && std::find(statement_forms.begin() + static_cast<std::ptrdiff_t>(mark),
                                  statement_forms.end(), e) != statement_forms.end();
        };
        const auto at = [&](size_t k) {
            return block.statements.begin() + static_cast<std::ptrdiff_t>(k);
        };
        Expr* top = child.expr.get();
        if (registered(top)) {
            if (child.kind == Stmt::Binding && !child.destructure && !child.destructure_part) {
                const ArmTarget target{ArmTarget::Assign, child.name, child.symbol, child.type};
                auto form = if_statement(*child.expr, target);
                child.expr = nullptr;
                child.annotation = child.type;
                child.mutable_binding = true;
                block.statements.insert(at(i + 1), std::move(form));
                ++i;
            } else if (child.kind == Stmt::Return) {
                const Type type = top->type;
                const std::string name = "$if" + std::to_string(++if_form_locals);
                auto local = make_stmt();
                local->kind = Stmt::Binding;
                local->span = top->span;
                local->name = name;
                local->type = type;
                local->annotation = type;
                local->mutable_binding = true;
                local->symbol = symbols_.Bind(name, type, true, top->span);
                const ArmTarget target{ArmTarget::Assign, name, local->symbol, type};
                auto form = if_statement(*child.expr, target);
                E read = local_name(name, local->symbol, type, top->span);
                if (type.needs_cleanup() || !type.copyable()) {
                    auto moved = make_expr();
                    moved->kind = Expr::Move;
                    moved->text = "move";
                    moved->type = type;
                    moved->span = read->span;
                    moved->args.push_back(std::move(read));
                    read = std::move(moved);
                }
                child.expr = std::move(read);
                block.statements.insert(at(i), std::move(form));
                block.statements.insert(at(i), std::move(local));
                i += 2;
            } else if (child.kind == Stmt::Discard || child.kind == Stmt::Expression) {
                const ArmTarget target{ArmTarget::Discard, "", -1, top->type};
                block.statements[i] = if_statement(*child.expr, target);
            } else if (child.kind == Stmt::Assign && child.op == "=" && child.place &&
                       child.place->kind == Expr::Name && child.place->symbol >= 0 &&
                       child.place->link_name.empty()) {
                const ArmTarget target{ArmTarget::Assign, child.place->text, child.place->symbol,
                                       child.place->type};
                block.statements[i] = if_statement(*child.expr, target);
            }
        }
        if (statement_forms.size() > mark) {
            i = hoist_statement_forms(block, i, registered);
        }
        if (statement_forms.size() > mark) {
            s.fail("E0901",
                   "an `if` expression with nested control flow, `break` / `continue` or `if "
                   "let name = ..` in an arm runs before its statement, so the statement may "
                   "evaluate only constants and immutable locals before it, and not in a `match` "
                   "arm or after `&&` / `||` / `??`; bind it with `let` first",
                   statement_forms.back()->span);
        }
        return i;
    }
    void check_match(Expr& e, std::optional<Type> expected, bool statement_context) {
        if (e.text == "if") {
            check_if_expression(e, std::move(expected));
            return;
        }
        if (if_let_name(e)) {
            check_if_let_name(e, std::move(expected));
            return;
        }
        e.statement_match = statement_context;
        expression(e.args[0]);
        const bool borrowed = e.args[0]->type.reference();
        const auto& type = borrowed ? *e.args[0]->type.element : e.args[0]->type;
        if (std::ranges::any_of(e.arms,
                                [](const auto& a) { return a && !a->alternatives.empty(); })) {
            std::vector<AstPtr<MatchArm>> expanded;
            expanded.reserve(e.arms.size() * 2);
            uint32_t next_or_group = 1;
            for (auto& arm : e.arms) {
                if (!arm || arm->alternatives.empty()) {
                    expanded.push_back(std::move(arm));
                    continue;
                }
                const uint32_t gid = next_or_group++;
                auto alts = std::move(arm->alternatives);
                arm->alternatives.clear();
                arm->or_group = gid;
                std::vector<AstPtr<MatchArm>> cloned_alts;
                cloned_alts.reserve(alts.size());
                for (const auto& alt : alts) {
                    auto copy = make_match_arm();
                    copy->span = alt.span;
                    copy->variant = alt.variant;
                    copy->fields = alt.fields;
                    copy->bindings = alt.bindings;
                    copy->payload_patterns = alt.payload_patterns;
                    copy->positional = alt.positional;
                    copy->or_group = gid;
                    copy->target_conditions = arm->target_conditions;
                    if (arm->guard) {
                        copy->guard = clone_ast_expr(*arm->guard);
                    }
                    if (arm->expr) {
                        copy->expr = clone_ast_expr(*arm->expr);
                    }
                    if (arm->body) {
                        copy->body = clone_ast_stmt(*arm->body);
                    }
                    cloned_alts.push_back(std::move(copy));
                }
                expanded.push_back(std::move(arm));
                for (auto& copy : cloned_alts) {
                    expanded.push_back(std::move(copy));
                }
            }
            e.arms = std::move(expanded);
        }
        if (type.integer() || type.character()) {
            check_value_match(e, type, std::move(expected), statement_context);
            return;
        }
        const auto* d = DistinctStructure(program, type);
        if (d && d->c_enum) {
            // R6a.7 slice 3 (spec 14): an open c enum matches its raw value; `.name` arms are
            // its constants, and `_` is required even when every constant is listed (E0604).
            const bool fallback = std::ranges::any_of(
                e.arms, [](const auto& arm) { return arm->wildcard && !arm->guard; });
            if (!fallback) {
                s.fail("E0604",
                       "a match on c enum '" + d->name + "' needs a `_` arm: any " +
                           display_type(d->fields[0].type) + " value is a valid '" + d->name + "'",
                       e.span);
            }
            const Type repr = d->fields[0].type;
            const Type enum_type = type; // `type` views e.args[0], rewrapped below
            dereference(e.args[0]);
            auto wrapped = make_expr();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = e.args[0]->span;
            wrapped->type = repr;
            wrapped->args.push_back(std::move(e.args[0]));
            e.args[0] = std::move(wrapped);
            for (auto& arm : e.arms) {
                if (arm->variant.empty()) {
                    continue;
                }
                const auto [_, member] = c_enum_member(arm->variant, enum_type);
                if (!member || !arm->fields.empty()) {
                    s.fail("E0100",
                           "c enum '" + d->name + "' has no constant '" + arm->variant.substr(1) +
                               "'",
                           arm->span);
                }
                MatchArm::ValuePattern pattern;
                pattern.span = arm->span;
                pattern.low = c_enum_literal(*member, arm->span);
                arm->values.push_back(std::move(pattern));
                arm->variant.clear();
            }
            check_value_match(e, repr, std::move(expected), statement_context);
            return;
        }
        if (TupleStructure(program, type) ||
            (type.form == Type::Named && (!type.traits || !type.traits->enumeration) &&
             (!d || !d->c_enum) && program.structures && program.structures->contains(type.name))) {
            check_struct_match(e, type, borrowed, std::move(expected), statement_context);
            return;
        }
        if (type.form == Type::Optional) {
            // RF2.d.6 (D1100): `if let _ = opt` is the match `{ _ => A, _ => B }` (spec 7,
            // D-C221): `_` matches always, so it never tests presence. Say what does.
            const bool if_let_wildcard =
                e.arms.size() == 2 && e.arms[0]->wildcard && e.arms[1]->wildcard;
            s.fail(
                "E0102",
                if_let_wildcard
                    ? "`if let _` / `while let _` on an optional never tests presence (`_` is the "
                      "catch-all pattern); write `if (value != null) { .. }`, or bind the "
                      "payload with `if let x = value { .. }`"
                    : "match requires a tagged enum scrutinee; unwrap an optional with `if "
                      "let x = value { .. } else { .. }` or `value ?? fallback`",
                e.span);
        }
        if (!type.traits || !type.traits->enumeration) {
            s.fail("E0102", "match requires a tagged enum, tuple, or struct scrutinee", e.span);
        }
        const auto& enumeration = *program.enumerations->at(type.name);
        std::set<size_t> covered;
        const exhaustive::Space space(program);
        std::vector<exhaustive::Row> rows; // unguarded arms, for E0310
        bool wildcard = false;
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        std::unordered_map<uint32_t, std::map<std::string, Type>> or_group_bindings;
        for (auto& arm : e.arms) {
            if (wildcard) {
                s.fail("E0311", "a match arm after the catch-all is unreachable", arm->span);
            }
            scopes.Push();
            // A borrowed scrutinee leaves nested results with their owner (R4a.7, D148): an
            // ignored or omitted payload discards nothing.
            if (arm->wildcard) {
                for (size_t v = 0; v < enumeration.variants.size() && !borrowed; ++v) {
                    if (!covered.contains(v)) {
                        for (const auto& field : enumeration.variants[v].fields) {
                            if (field.type.contains_result()) {
                                s.fail("E0301",
                                       "a catch-all cannot silently discard a nested result; bind "
                                       "and handle it or explicitly discard the scrutinee",
                                       arm->span);
                            } else if (field.type.contains_linear()) {
                                FailUnconsumed(program, s, field.type,
                                                "a catch-all cannot drop a linear payload; bind it",
                                                arm->span);
                            }
                        }
                    }
                }
                wildcard = !arm->guard;
                if (wildcard) {
                    rows.push_back({exhaustive::Pat{}});
                }
            } else {
                if (!arm->values.empty() || arm->is_struct_pattern) {
                    s.fail("E0102",
                           "expected enum variant pattern for '" + display_type(type) + "'",
                           arm->span);
                }
                // D486: a variant arm of an owned match takes the value apart (payload moved
                // out or dropped field by field), which would skip the enum's destructor.
                if (!borrowed && enumeration.has_destructor()) {
                    s.fail("E0206",
                           "cannot match '" + enumeration.name +
                               "' by value: it has a custom destructor (match a borrow instead)",
                           arm->span);
                }
                if ((type.form == Type::Result) != arm->positional) {
                    s.fail("E0102",
                           "result patterns use ok(...) / err(...); enum patterns use .variant",
                           arm->span);
                }
                auto variant = variant_named(arm->variant, arm->span, type);
                arm->variant_index = variant->second;
                WarnVariantDeprecated(program, unit, s, enumeration, arm->variant_index, arm->span);
                CheckVariantGate(s,*arm, enumeration.variants[arm->variant_index]);
                links_.IndexVariant(arm->variant, arm->span, enumeration, arm->variant_index);
                if (type.form == Type::Result &&
                    arm->fields.size() != enumeration.variants[arm->variant_index].fields.size()) {
                    s.fail("E0102", "result pattern payload count does not match its variant",
                           arm->span);
                }
                const bool has_subpatterns = !arm->payload_patterns.empty();
                exhaustive::Pat arm_pattern{
                    exhaustive::Pat::Kind::kCtor, arm->variant_index, {}, {}};
                arm_pattern.subs.resize(enumeration.variants[arm->variant_index].fields.size());
                if (has_subpatterns) {
                    arm->field_paths.clear();
                    arm->field_tests.clear();
                    arm->drop_paths.clear();
                    arm->symbols.clear();
                    arm->types.clear();
                    std::set<size_t> fields;
                    bool refutable = false;
                    std::vector<std::string> leaf_bindings;
                    for (size_t i = 0; i < arm->fields.size(); ++i) {
                        auto [field, index] = variant_field(enumeration, arm->variant_index,
                                                            arm->fields[i], arm->span);
                        if (!fields.insert(index).second) {
                            s.fail("E0101", "duplicate payload field in match pattern", arm->span);
                        }
                        arm->field_indices.push_back(index);
                        check_match_subpattern(*arm, *arm->payload_patterns[i], field->type,
                                               borrowed, e.args[0]->type.form, {index}, refutable,
                                               leaf_bindings);
                        arm_pattern.subs[index] =
                            space.Lower(*arm->payload_patterns[i], field->type);
                    }
                    arm->bindings = std::move(leaf_bindings);
                    const auto& payload = enumeration.variants[arm->variant_index].fields;
                    for (size_t i = 0; i < payload.size(); ++i) {
                        if (!borrowed && !fields.contains(i)) {
                            if (payload[i].type.contains_result()) {
                                s.fail("E0301",
                                       "a result-bearing payload field cannot be omitted from a "
                                       "match pattern",
                                       arm->span);
                            } else if (payload[i].type.contains_linear()) {
                                FailUnconsumed(program, s, payload[i].type,
                                                "a linear payload field cannot be omitted from a "
                                                "match pattern",
                                                arm->span);
                            } else if (MayNeedDrop(payload[i].type)) {
                                arm->drop_paths.push_back({{i}, payload[i].type});
                            }
                        }
                    }
                    if (arm->guard || refutable ? covered.contains(arm->variant_index)
                                                : !covered.insert(arm->variant_index).second) {
                        s.fail("E0311", "duplicate enum match arm", arm->span);
                    }
                } else {
                    // D649: a guarded arm covers nothing; after an unguarded arm of its variant it
                    // is unreachable.
                    if (arm->guard ? covered.contains(arm->variant_index)
                                   : !covered.insert(arm->variant_index).second) {
                        s.fail("E0311", "duplicate enum match arm", arm->span);
                    }
                    std::set<size_t> fields;
                    for (size_t i = 0; i < arm->fields.size(); ++i) {
                        auto [field, index] = variant_field(enumeration, arm->variant_index,
                                                            arm->fields[i], arm->span);
                        if (!fields.insert(index).second) {
                            s.fail("E0101", "duplicate payload field in match pattern", arm->span);
                        }
                        arm->field_indices.push_back(index);
                        auto binding_type = borrowed
                                                ? Type::compose(e.args[0]->type.form, field->type)
                                                : field->type;
                        arm->types.push_back(binding_type);
                        ChargeValueResults(program, s, binding_type, arm->span);
                        arm->symbols.push_back(
                            arm->bindings[i] == "_"
                                ? -1
                                : symbols_.Bind(arm->bindings[i], binding_type, false, arm->span));
                        if (!borrowed && arm->bindings[i] == "_" && field->type.contains_result()) {
                            s.fail(
                                "E0301",
                                "a nested result payload must be bound and handled or explicitly "
                                "discarded",
                                arm->span);
                        } else if (!borrowed && arm->bindings[i] == "_" &&
                                   field->type.contains_linear()) {
                            FailUnconsumed(program, s, field->type, "a linear payload cannot be bound to `_`",
                                            arm->span);
                        }
                    }
                    const auto& payload = enumeration.variants[arm->variant_index].fields;
                    for (size_t i = 0; i < payload.size(); ++i) {
                        if (!borrowed && !fields.contains(i) && payload[i].type.contains_result()) {
                            s.fail("E0301",
                                   "a result-bearing payload field cannot be omitted from a match "
                                   "pattern",
                                   arm->span);
                        } else if (!borrowed && !fields.contains(i) &&
                                   payload[i].type.contains_linear()) {
                            FailUnconsumed(program, s, payload[i].type,
                                            "a linear payload field cannot be omitted from a match "
                                            "pattern",
                                            arm->span);
                        }
                    }
                }
                if (!arm->guard) {
                    rows.push_back({std::move(arm_pattern)});
                }
                if (arm->or_group != 0) {
                    std::map<std::string, Type> cur_bindings;
                    for (size_t i = 0; i < arm->bindings.size() && i < arm->symbols.size() &&
                                       i < arm->types.size();
                         ++i) {
                        if (arm->symbols[i] >= 0 && arm->bindings[i] != "_") {
                            cur_bindings.emplace(arm->bindings[i], arm->types[i]);
                        }
                    }
                    auto [git, inserted] = or_group_bindings.emplace(arm->or_group, cur_bindings);
                    if (!inserted) {
                        if (git->second.size() != cur_bindings.size()) {
                            s.fail("E0102", "alternative patterns in `|` must bind the same names",
                                   arm->span);
                        }
                        for (const auto& [bname, bty] : cur_bindings) {
                            const auto fit = git->second.find(bname);
                            if (fit == git->second.end()) {
                                s.fail("E0102",
                                       "alternative patterns in `|` bind mismatched name '" +
                                           bname + "'",
                                       arm->span);
                            }
                            if (fit->second != bty) {
                                s.fail("E0102",
                                       "alternative patterns in `|` bind '" + bname +
                                           "' with mismatched types (`" +
                                           display_type(fit->second) + "` vs `" +
                                           display_type(bty) + "`)",
                                       arm->span);
                            }
                        }
                    }
                }
            }
            match_guard(*arm);
            match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
            scopes.Pop();
        }
        // H5.4b: exhaustive per configuration: inactive variants need no arm. Payload
        // sub-patterns cover a variant together (`.f { on: true }` + `.f { on: false }`).
        if (!wildcard) {
            if (const auto witness = space.Missing(rows, std::span(&type, 1))) {
                s.fail("E0310",
                       "enum match must cover every variant or include a catch-all (missing `" +
                           witness->front() + "`)",
                       e.span);
            }
        }
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
    }
    // L8 (D649): the guard runs with the arm's bindings in scope and must not move anything
    // (a failed guard re-dispatches to later arms, which still see the scrutinee whole).
    static const Expr* guard_move(const Expr& e) {
        if (e.kind == Expr::Move) {
            return &e;
        }
        for (const auto& arg : e.args) {
            if (const Expr* found = arg ? guard_move(*arg) : nullptr) {
                return found;
            }
        }
        return nullptr;
    }
    void match_guard(MatchArm& arm) {
        if (!arm.guard) {
            return;
        }
        expression(arm.guard, Type{"bool"});
        if (arm.guard->type != Type{"bool"}) {
            s.fail("E0102",
                   "a match guard must be 'bool', found '" + display_type(arm.guard->type) + "'",
                   arm.guard->span);
        }
        if (const Expr* moved = guard_move(*arm.guard)) {
            s.fail("E0313", "a match guard cannot move a value; borrow it or test a copy instead",
                   moved->span);
        }
    }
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
    void value_match_block_arm(MatchArm& arm, bool if_arm) {
        const Stmt& body = *arm.body;
        bool straight = body.kind == Stmt::Block;
        bool loop_exit = false;
        if (straight) {
            for (const auto& st : body.statements) {
                if (!st) {
                    continue;
                }
                switch (st->kind) {
                case Stmt::Binding:
                case Stmt::Assign:
                case Stmt::Expression:
                case Stmt::Discard:
                case Stmt::Return:
                    break;
                case Stmt::Break:
                case Stmt::Continue:
                    loop_exit = true;
                    straight = false;
                    break;
                default:
                    straight = false;
                    break;
                }
            }
        }
        if (arm.expr) { // D1107: statements before an `if` arm's value
            if (arm.terminates || loop_exit) {
                s.fail("E0102",
                       "this `if` expression arm always leaves (`return` / `break` / a panic) "
                       "before its value, so the value is never reached; remove the value or "
                       "the leaving statement",
                       arm.span);
            }
            if_statement_form_needed = if_statement_form_needed || !straight;
            return;
        }
        if (arm.terminates && straight) {
            return;
        }
        if (if_arm) {
            if (!arm.terminates && !loop_exit) {
                s.fail("E0102",
                       "an `if` expression arm must end in its value (an expression without "
                       "`;`: `{ a }`) or leave with `return`, `break` or a panic",
                       arm.span);
            }
            // D1121: it leaves after nested control flow, or with `break` / `continue`.
            arm.terminates = true;
            if_statement_form_needed = true;
            return;
        }
        if (!arm.terminates && !loop_exit) {
            s.fail("E0102",
                   if_arm ? "an `if` expression arm must end in its value (an expression without "
                            "`;`: `{ a }`) or leave with `return` or a panic"
                          : "a block arm of a value-producing match must leave with `return` or "
                            "a panic (blocks yield no value); give the value as an expression "
                            "arm `pattern => value,`",
                   arm.span);
            return;
        }
        s.fail("E0901",
               std::string(if_arm ? "an `if` expression arm"
                                  : "a block arm of a value-producing "
                                    "match") +
                   " supports only straight-line statements ending in `return` or a panic for "
                   "now (`break` / `continue` / nested control flow: use " +
                   (if_arm ? "an `if`" : "a match") + " statement)",
               arm.span);
    }
    // D1107: an expression arm (or an `if` arm's value) that calls a `never` fn (a panic,
    // `process::exit`) leaves: it joins any arm type, like a leaving block arm. Such a call's
    // natural type is void (Function::never_result), so a void call is checked without the
    // arms' expected type and leaves when the checked call terminates.
    bool void_call_value(const E& value) {
        if (value->kind != Expr::Call && value->kind != Expr::MethodCall) {
            return false;
        }
        const auto natural = hint(value);
        return natural && *natural == Type{"void"};
    }
    void match_arm_body(MatchArm& arm, std::optional<Type>& common, bool statement_context,
                        bool& all_return, bool if_arm = false) {
        Type arm_type;
        if (arm.body) {
            arm.terminates = statement(*arm.body, false);
            if (!statement_context) {
                value_match_block_arm(arm, if_arm);
            }
        }
        if (arm.expr) {
            if (!statement_context && void_call_value(arm.expr)) {
                expression(arm.expr);
                arm.terminates = arm.expr->terminates;
                arm_type = arm.expr->type;
            } else {
                expression(arm.expr, common);
                arm_type = arm.expr->type;
            }
        }
        if (!arm.terminates) {
            if (!common) {
                common = arm_type;
            } else if (*common != arm_type) {
                s.fail("E0102",
                       if_arm ? "`if` expression arms must have a common type: found '" +
                                    display_type(*common) + "' and '" + display_type(arm_type) + "'"
                              : "match arms must have a common result type",
                       arm.span);
            }
        }
        all_return = all_return && arm.terminates;
    }
    // Integer / char match (R2.2, D539-D543): literal, inclusive-range and or-patterns. Patterns
    // never overlap (E0311), so lowering may test them in any order; without `_` the patterns
    // must cover the whole domain (E0310).
    void check_value_match(Expr& e, const Type& type, std::optional<Type> expected,
                           bool statement_context) {
        if (e.args[0]->type.reference()) {
            s.fail("E0102", "integer and char matches take a value; dereference the scrutinee",
                   e.args[0]->span);
        }
        MatchIntervals matches;
        bool wildcard = false;
        bool all_return = true;
        std::optional<Type> common = std::move(expected);
        size_t arm_index = 0;
        for (auto& arm : e.arms) {
            ++arm_index;
            if (wildcard) {
                s.fail("E0311", "a match arm after the catch-all is unreachable", arm->span);
            }
            if (arm->wildcard) {
                wildcard = !arm->guard;
            } else if (arm->values.empty()) {
                s.fail("E0102",
                       "a " + display_type(type) +
                           " match takes literal, `a..=b` range or `_` patterns",
                       arm->span);
            }
            for (auto& pattern : arm->values) {
                auto bound = [&](E& value) {
                    expression(value, type);
                    return PatternConstant(program, s, type, *value);
                };
                const Wide low = bound(pattern.low);
                const Wide high = pattern.high ? bound(pattern.high) : low;
                matches.Add(s, pattern, low, high, arm_index, arm->guard != nullptr);
            }
            scopes.Push();
            match_guard(*arm);
            match_arm_body(*arm, common, statement_context, all_return, e.text == "if let");
            scopes.Pop();
        }
        matches.Check(program, s, type, wildcard, e.span);
        e.type = common.value_or(Type{"void"});
        e.terminates = all_return;
    }
    // These shortcuts take one unqualified type and a member. The parser keeps
    // both separators as dots in text, but `::` always requires module lookup.
    static bool simple_type_member_call(const Expr& e) {
        return e.kind == Expr::Call && e.module_segments == 0;
    }
    bool char_from_u32(const Expr& e) const {
        return simple_type_member_call(e) && e.text == "char.from_u32" && !scopes.HasLocalRoot(e.text);
    }
    // D687 (H2.5, was D556 std-only): `StringView.from_utf8_unchecked(bytes)` is an ordinary
    // unsafe operation (history.md#raw-memory list item 9) wherever `StringView` names the std
    // type: imported (any alias) or, inside the shipped std, by its bare name.
    bool retype_primitive(const Expr& e) const {
        constexpr std::string_view member = ".from_utf8_unchecked";
        if (!simple_type_member_call(e) || e.type_args || !e.text.ends_with(member) ||
            scopes.HasLocalRoot(e.text)) {
            return false;
        }
        const auto root = e.text.substr(0, e.text.size() - member.size());
        if (const auto found = unit.builtin_types.find(root); found != unit.builtin_types.end()) {
            return found->second == LangItem::StringView && program.lang_struct(found->second);
        }
        const auto* view = program.lang_struct(LangItem::StringView);
        return unit.shipped_std && view && root == view->name;
    }
    // H2.2c (D573): `Slice.from_raw_parts(..)` / `SliceMut.from_raw_parts_mut(..)`; DF.3c
    // (D772): the split anchor `SliceMut.from_raw_parts_split(anchor, ..)`.
    // RF1.j (F-016): `Slice<u8>.from_raw_parts(..)` writes the element type on the type.
    bool raw_view_call(const Expr& e) const {
        return simple_type_member_call(e) && (!e.type_args || e.type_args_on_type) &&
               (e.text == "Slice.from_raw_parts" || e.text == "SliceMut.from_raw_parts_mut" ||
                e.text == "SliceMut.from_raw_parts_split") &&
               !scopes.HasLocalRoot(e.text);
    }
    void expand_name(E& e) {
        if (e->kind != Expr::Name || e->text.find('.') == std::string::npos ||
            !scopes.HasLocalRoot(e->text)) {
            return;
        }
        auto text = e->text;
        auto span = e->span;
        size_t dot = text.find('.');
        auto base = make_expr();
        base->kind = Expr::Name;
        base->text = text.substr(0, dot);
        base->span = span;
        while (dot != std::string::npos) {
            size_t start = dot + 1;
            dot = text.find('.', start);
            auto member = make_expr();
            member->kind = Expr::Member;
            member->text = text.substr(start, dot - start);
            member->span = span;
            member->args.push_back(std::move(base));
            base = std::move(member);
        }
        e = std::move(base);
    }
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
    const Enumeration* bare_generic_variant(const Expr& e) {
        const auto dot = e.text.find_last_of('.');
        if (dot == std::string::npos || dot == 0 || (e.type_args && e.type_args_on_type)) {
            return nullptr;
        }
        Module* owner = nullptr;
        return FindTemplate(program, unit, e.text.substr(0, dot), &owner).second;
    }
    std::optional<Type> infer_literal(E& e, const std::optional<Type>& expected,
                                      std::vector<bool>& checked) {
        if (e->type_args || e->text.empty() || e->args.empty()) {
            return {};
        }
        Module* owner = nullptr;
        // A variant payload `Opt.some { v: .. }` infers the enum's instance the same way.
        Enumeration* variant_of = nullptr;
        const std::vector<Field>* fields = nullptr;
        std::string template_name = e->text;
        if (const auto dot = e->text.find_last_of('.'); dot != std::string::npos && dot != 0) {
            if (auto* en = FindTemplate(program, unit, e->text.substr(0, dot), &owner).second) {
                for (const auto& v : en->variants) {
                    if (v.name == e->text.substr(dot + 1)) {
                        variant_of = en;
                        fields = &v.fields;
                        template_name = e->text.substr(0, dot);
                    }
                }
            }
        }
        Structure* generic =
            variant_of ? nullptr : FindTemplate(program, unit, e->text, &owner).first;
        // A re-export in an incomplete std::ops overlay cannot redirect range syntax.
        if (e->text == range_alias || e->text == inclusive_range_alias) {
            const auto role = e->text == range_alias ? LangItem::Range : LangItem::RangeInclusive;
            if (!program.is_lang_item(role, generic)) {
                s.fail("E0801",
                       "missing shipped lang item '" + std::string(lang_item_spec(role).name()) +
                           "'",
                       e->span);
            }
        }
        if (!generic && !variant_of) {
            return {};
        }
        if (generic) {
            fields = &generic->fields;
        }
        if (expected) {
            const void* of = nullptr;
            if (auto found = program.structures->find(expected->name);
                found != program.structures->end()) {
                of = found->second->instance_of;
            } else if (auto en = program.enumerations->find(expected->name);
                       en != program.enumerations->end()) {
                of = en->second->instance_of;
            }
            if (of && (of == generic || of == variant_of)) {
                return {};
            }
        }
        const auto& generics = generic ? generic->generics : variant_of->generics;
        for (const auto& p : generics) {
            if (p.const_type) {
                return {};
            }
        }
        Function shape;
        shape.generics = generics;
        Bindings bound(shape.generics.size());
        checked.assign(e->args.size(), false);
        const auto pattern_of = [&](size_t i) -> const Type* {
            for (const auto& f : *fields) {
                if (f.name == e->field_names[i]) {
                    return &f.type;
                }
            }
            return nullptr;
        };
        for (size_t i = 0; i < e->args.size(); ++i) {
            const Type* pattern = pattern_of(i);
            if (!pattern || !mentions_unbound(shape, *pattern, bound)) {
                continue;
            }
            Bindings trial = bound;
            std::optional<Type> told;
            {
                const bool outer = infer_hint;
                infer_hint = true;
                told = hint(e->args[i]);
                infer_hint = outer;
            }
            if (told && unify(shape, *pattern, *told, trial)) {
                bound = std::move(trial);
            }
            if (!mentions_unbound(shape, *pattern, bound)) {
                continue;
            }
            expression(e->args[i]);
            checked[i] = true;
            if (!unify(shape, *pattern, e->args[i]->type, bound)) {
                s.fail("E0102",
                       "field '" + e->field_names[i] + "' of '" + e->text + "' is " +
                           display_type(e->args[i]->type) + ", which does not fit " +
                           display_type(*pattern),
                       e->args[i]->span);
            }
        }
        std::vector<Type> args;
        for (size_t i = 0; i < bound.size(); ++i) {
            if (!bound[i]) {
                std::string message = "cannot infer type parameter '" + shape.generics[i].name +
                                      "' of '" + template_name + "' from its fields; write ";
                message += template_name;
                message += "<..>";
                message += e->text.substr(template_name.size());
                message += " { .. }";
                s.fail("E0102", message, e->span);
            }
            if (!shape.generics[i].ref && !shape.generics[i].owned_bound &&
                !shape.generics[i].fn_signature && stores_borrow(*bound[i])) {
                RejectBorrowedArgument(program, s, e->span, generics[i], *bound[i], template_name,
                                         BoundOwner(program, generics), false);
            } else if (!shape.generics[i].ref && shape.generics[i].fn_signature &&
                       shape.generics[i].transfer_bound && stores_borrow(*bound[i])) {
                diagnostic_rules::fail(
                    s, diagnostic_rules::borrow_transfer_capture, e->span,
                    "closure for '" + shape.generics[i].name + "' in '" + template_name +
                        "' borrows its captures, but a Transfer closure may outlive this frame "
                        "(move them in with `fn [move x, ..]`)",
                    "pass-closure",
                    "Pass a closure whose captures own their data for the lifetime of the task.",
                    shape.generics[i].name);
            }
            args.push_back(*bound[i]);
        }
        return InstantiateType(program, generic, variant_of, std::move(args), &unit, e->span);
    }
    Type literal_type(const Expr& e, const std::optional<Type>& expected) {
        Type written{e.text};
        if (e.type_args && !e.type_args_on_type) {
            written.args = e.type_args;
            return ResolveType(program, unit, written, e.span);
        }
        Module* owner = nullptr;
        if (auto* generic = FindTemplate(program, unit, e.text, &owner).first;
            generic && expected) {
            if (auto found = program.structures->find(expected->name);
                found != program.structures->end() && found->second->instance_of == generic) {
                return *expected;
            }
        }
        return ResolveType(program, unit, written, e.span);
    }
    bool template_path(const Expr& e) {
        if (e.kind != Expr::Name && e.kind != Expr::Initializer) {
            return false;
        }
        Module* owner = nullptr;
        // D477: a generic alias names its target's instance in a literal / variant path
        // (`Twin<u8> { .. }`, `OptA<u8>.some { .. }`); what it expands to is checked there.
        if (!e.type_args_on_type) {
            return e.kind == Expr::Initializer &&
                   (FindTemplate(program, unit, e.text, &owner).first ||
                    FindGenericAlias(program, unit, e.text, &owner));
        }
        const auto dot = e.text.find_last_of('.');
        return dot != std::string::npos && dot != 0 &&
               (FindTemplate(program, unit, e.text.substr(0, dot), &owner).second ||
                FindGenericAlias(program, unit, e.text.substr(0, dot), &owner));
    }
    // c5 slice 6 (D483): `Twin<u8>.make()` through a generic alias calls the target template's
    // method on the expanded instance (`Pair<u8, u8>.make()`). An alias whose target template
    // lives in another module keeps E0901.
    // The text naming `name` of module `module_name` from this unit (own module, an imported
    // symbol, or an imported module's alias), or "" when it has none.
    std::string spelling_from_unit(const std::string& module_name, const std::string& name) {
        if (module_name == module.name) {
            return name;
        }
        if (const auto* symbol = FindImportedSymbol(unit, name);
            symbol && symbol->name == name &&
            program.units[symbol->unit]->module.name == module_name) {
            return name;
        }
        for (const auto& [alias, index] : unit.imports) {
            if (program.units[index]->module.name == module_name) {
                std::string spelled = alias;
                spelled += '.';
                spelled += name;
                return spelled;
            }
        }
        // F-031: reached through an alias only (neither the target nor its module imported).
        for (size_t index = 0; index < program.units.size(); ++index) {
            if (program.units[index]->module.name == module_name) {
                return HiddenUnitPrefix(index) + '.' + name;
            }
        }
        return {};
    }
    // D476 + RF2.d.2 (F-031): `Alias<A>.m()` / `Alias.m()` through a type alias calls the
    // target's method: the text becomes the target's template (`Flags.empty`) and its args
    // move onto the type, as if written `Flags<Feature>.empty()`.
    void alias_owner_call(const E& e) {
        if (e->kind != Expr::Call || (e->type_args && !e->type_args_on_type)) {
            return;
        }
        const auto dot = e->text.find_last_of('.');
        if (dot == std::string::npos || dot == 0) {
            return;
        }
        const auto head = e->text.substr(0, e->text.find('.'));
        for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
            if (i->contains(head)) {
                return; // a local value, not a type
            }
        }
        Module* owner = nullptr;
        TypeAlias* alias =
            FindGenericAlias(program, unit, e->text.substr(0, dot), &owner, !e->type_args);
        if (!alias || !owner || (alias->generics.empty() != !e->type_args)) {
            return;
        }
        Type written{e->text.substr(0, dot)};
        written.args = e->type_args;
        const Type instance = ResolveLocalType(program, unit, scopes, written, e->span);
        if (!e->type_args) {
            const std::string* name = nullptr;
            const std::string* module_name = nullptr;
            const std::vector<Type>* args = nullptr;
            if (auto st = program.structures->find(instance.name);
                st != program.structures->end()) {
                const auto* own = st->second->instance_of ? st->second->instance_of : st->second;
                name = &own->name;
                module_name = &own->module_name;
                args = st->second->instance_of ? &st->second->instance_args : nullptr;
            } else if (auto en = program.enumerations->find(instance.name);
                       en != program.enumerations->end()) {
                const auto* own = en->second->instance_of ? en->second->instance_of : en->second;
                name = &own->name;
                module_name = &own->module_name;
                args = en->second->instance_of ? &en->second->instance_args : nullptr;
            }
            if (!name) {
                return;
            }
            const auto spelled = spelling_from_unit(*module_name, *name);
            if (spelled.empty()) {
                return;
            }
            e->text = spelled + e->text.substr(dot);
            if (HiddenUnitIndex(spelled.substr(0, spelled.find('.')))) {
                e->module_segments = 1; // the hidden prefix is the module path
            }
            if (args) {
                auto rewritten = std::make_shared<TypeArguments>();
                for (const auto& a : *args) {
                    rewritten->push_back(TypeArgument{a, nullptr, e->span, true});
                }
                e->type_args = std::move(rewritten);
                e->type_args_on_type = true;
            }
            return;
        }
        const std::string* name = nullptr;
        const std::string* module_name = nullptr;
        const std::vector<Type>* args = nullptr;
        if (auto st = program.structures->find(instance.name);
            st != program.structures->end() && st->second->instance_of) {
            name = &st->second->instance_of->name;
            module_name = &st->second->instance_of->module_name;
            args = &st->second->instance_args;
        } else if (auto en = program.enumerations->find(instance.name);
                   en != program.enumerations->end() && en->second->instance_of) {
            name = &en->second->instance_of->name;
            module_name = &en->second->instance_of->module_name;
            args = &en->second->instance_args;
        }
        if (!name || *module_name != owner->name) {
            return;
        }
        const auto start = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
        const auto prefix =
            start == std::string::npos ? std::string() : e->text.substr(0, start + 1);
        e->text = prefix + *name + e->text.substr(dot);
        auto rewritten = std::make_shared<TypeArguments>();
        for (const auto& a : *args) {
            rewritten->push_back(TypeArgument{a, nullptr, e->span, true});
        }
        e->type_args = std::move(rewritten);
    }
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
                                        const std::string& method, Span span) {
        const auto owner = SpellingKey(program, unit, Type{owner_text});
        if (!owner) {
            return {};
        }
        const auto wanted = SpellingKey(program, unit, qualifier);
        const bool caller_interface = [&] {
            const std::string name = qualifier.name.str();
            const Module* home = &unit.module;
            std::string local = name;
            if (auto member = FindModuleMember(program, unit, name)) {
                home = member->first;
                local = member->second;
            }
            return std::ranges::any_of(home->interfaces,
                                       [&](const auto& i) { return i.name == local; });
        }();
        // The qualifier may name an interface only the owner's module sees
        // (`m::Vec3.Mul<m::Vec3>`): its name read there, its args here.
        std::optional<std::string> wanted_there;
        if (auto member =
                caller_interface ? std::nullopt : FindModuleMember(program, unit, owner_text)) {
            Unit* there = FindDeclaringUnit(program, *member->first);
            auto name =
                there ? SpellingKey(program, *there, Type{qualifier.name.str()}) : std::nullopt;
            auto args = SpellingKey(program, unit, qualifier);
            const auto open = args ? args->find('<') : std::string::npos;
            if (name && args) {
                wanted_there = *name + (open == std::string::npos ? "" : args->substr(open));
            }
        }
        const auto search = [&](Unit& u, const std::string& prefix) -> std::string {
            for (const auto& f : u.module.functions) {
                if (!f.conformance_qualifier || f.poisoned) {
                    continue;
                }
                const auto dot = f.name.rfind('.');
                if (dot == std::string::npos || f.name.substr(dot + 1) != method ||
                    SpellingKey(program, u, Type{f.name.substr(0, dot)}) != owner) {
                    continue;
                }
                const auto q = SpellingKey(program, u, *f.conformance_qualifier);
                if (q && (q == wanted || (wanted_there && q == wanted_there))) {
                    return prefix + qualified_member_name(f);
                }
            }
            return {};
        };
        std::vector<std::pair<std::string, std::string>> hits; // (callee text, module)
        if (auto found = search(unit, ""); !found.empty()) {
            hits.emplace_back(std::move(found), unit.module.name);
        }
        for (const auto& [alias, index] : unit.imports) {
            Unit& there = *program.units[index];
            if (auto found = search(there, alias + '.'); !found.empty()) {
                if (std::ranges::none_of(
                        hits, [&](const auto& h) { return h.second == there.module.name; })) {
                    hits.emplace_back(std::move(found), there.module.name);
                }
            }
        }
        if (hits.size() > 1) {
            std::string modules;
            for (const auto& h : hits) {
                modules += (modules.empty() ? "" : " and ") + ("module " + h.second);
            }
            s.fail("E0416",
                   "method '" + method + "' of " + owner_text +
                       " is ambiguous between conformances; members in " + modules,
                   span);
        }
        return hits.empty() ? std::string() : hits[0].first;
    }
    void qualified_member_call(const E& e) {
        if (e->kind != Expr::Call || !e->type_args || !e->type_args_on_type) {
            return;
        }
        const auto last = e->text.rfind('.');
        if (last == std::string::npos || last == 0) {
            return;
        }
        const auto mid = e->text.rfind('.', last - 1);
        if (mid == std::string::npos || mid == 0) {
            return;
        }
        Type qualifier{e->text.substr(mid + 1, last - mid - 1)};
        qualifier.args = e->type_args;
        auto key = e->text.substr(0, mid + 1) + qualifier_text(qualifier) + e->text.substr(last);
        if (!functions.contains(key)) {
            key = resolved_qualified_call(e->text.substr(0, mid), qualifier,
                                          e->text.substr(last + 1), e->span);
            if (key.empty()) {
                return;
            }
        }
        e->text = std::move(key);
        e->type_args = nullptr;
        e->type_args_on_type = false;
    }
    // H4.3: `m::S.rest` / `m::S.rest(..)` with `S` another module's static -> a member /
    // method chain on the place `m::S` (a qualified constant's members stay a value path).
    void static_path(Expr& e) {
        if ((e.kind != Expr::Name && e.kind != Expr::Call) || e.module_segments == 0) {
            return;
        }
        size_t boundary = e.text.find('.');
        for (size_t i = 1; i < e.module_segments && boundary != std::string::npos; ++i) {
            boundary = e.text.find('.', boundary + 1);
        }
        const auto member_end =
            boundary == std::string::npos ? boundary : e.text.find('.', boundary + 1);
        if (member_end == std::string::npos) {
            return;
        }
        const auto path = e.text.substr(0, member_end);
        const auto imported = FindModuleMember(program, unit, path);
        if (!imported || !imported->first) {
            return;
        }
        const auto& [target, member] = *imported;
        const bool is_static = std::ranges::any_of(
            target->globals, [&](const auto& g) { return g.is_static && g.name == member; });
        if (!is_static) {
            return;
        }
        auto chain = make_expr();
        chain->kind = Expr::Name;
        chain->text = path;
        chain->module_segments = e.module_segments;
        chain->span = e.span;
        std::string rest = e.text.substr(member_end + 1);
        std::string method;
        if (e.kind == Expr::Call) {
            const auto last = rest.rfind('.');
            method = last == std::string::npos ? rest : rest.substr(last + 1);
            rest = last == std::string::npos ? std::string() : rest.substr(0, last);
        }
        size_t start = 0;
        while (!rest.empty() && start <= rest.size()) {
            const auto end = std::min(rest.find('.', start), rest.size());
            auto field = make_expr();
            field->kind = Expr::Member;
            field->text = rest.substr(start, end - start);
            field->span = e.span;
            field->args.push_back(std::move(chain));
            chain = std::move(field);
            start = end + 1;
        }
        if (e.kind == Expr::Call) {
            e.args.insert(e.args.begin(), std::move(chain));
            e.kind = Expr::MethodCall;
            e.text = method;
            e.module_segments = 0;
        } else {
            e = std::move(*chain);
        }
    }
    void validate_qualification(const E& e) {
        static_path(*e);
        if (e->kind == Expr::Call &&
            (payloadless_variant_receiver(*e) || imported_constant_receiver(*e))) {
            // Call the method on the variant or constant value.
            const auto dot = e->text.find_last_of('.');
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->module_segments = e->module_segments;
            object->span = e->span;
            e->module_segments = 0;
            e->text = e->text.substr(dot + 1);
            e->kind = Expr::MethodCall;
            e->args.insert(e->args.begin(), std::move(object));
        }
        qualified_member_call(e);
        alias_owner_call(e);
        // Explicit arguments on a resolved callee are checked in generic_call.
        // A method of a call result (`p.f().cast<u8>()`) resolves its args like `v.m<T>()`.
        // D476: `Pair<u8>.make()` binds a generic struct's params on its method.
        const auto owner_args = [&] {
            const auto dot = e->text.find_last_of('.');
            Module* owner = nullptr;
            if (dot == std::string::npos) {
                return false;
            }
            // is1-a6b review: `Bx<i32>.Score.score(&b)` -> the args are the owner's (`Bx`),
            // the callee the qualified member's key `Bx.Score.score` (D719).
            auto owner_end = dot;
            if (auto [generic, generic_enum] =
                    FindTemplate(program, unit, e->text.substr(0, dot), &owner);
                !generic && !generic_enum) {
                const auto mid = dot > 1 ? e->text.rfind('.', dot - 1) : std::string::npos;
                if (mid == std::string::npos || mid == 0) {
                    return false;
                }
                if (auto [g, ge] = FindTemplate(program, unit, e->text.substr(0, mid), &owner);
                    !g && !ge) {
                    return false;
                }
                owner_end = mid;
            }
            // A local template with no matching method is not a module alias.
            if (owner == &module && !functions.contains(e->text) && !module_import(e->text) &&
                !static_bound_param(e->text)) {
                return false;
            }
            const auto* f = find_function(e->text, e->span);
            return f && f->owner_generics &&
                   (owner_end == dot ||
                    (f->conformance_qualifier && qualified_member_name(*f) == e->text));
        };
        // D-C369: `f<A>` / `Type<A>.m` as a value binds its args where the Name resolves
        // (generic_function_value).
        const auto fn_value = [&] {
            return e->kind == Expr::Name && !scopes.HasLocalRoot(e->text) &&
                   (e->type_args_on_type ? owner_args()
                                         : find_function(e->text, e->span) != nullptr);
        };
        const auto call = [&] {
            if (e->kind != Expr::Call) {
                return false;
            }
            if (e->type_args_on_type && !owner_args()) {
                return false;
            }
            if (scopes.HasLocalRoot(e->text)) {
                // A binding shadows any function of the same name. Only a
                // method on the bound value can take its own type arguments.
                return e->text.find('.') != std::string::npos;
            }
            return memory_intrinsic_name(e->text) || find_function(e->text, e->span);
        };
        if (e->type_args && !template_path(*e) && e->kind != Expr::MethodCall && !fn_value() &&
            !raw_view_call(*e) && !call()) {
            const auto path = GenericPath(*e);
            const auto at = GenericNameSpan(s, path, *e->type_args, e->span);
            if (scopes.HasLocalRoot(path)) {
                s.fail("E0102", "binding '" + path + "' is not generic; drop the type arguments",
                       at);
            }
            if (e->kind == Expr::Initializer || e->type_args_on_type) {
                // A qualifier like Vec.Mul<u8>.mul names a member, not a module
                // or a type called Vec.Mul. A failed qualifier lookup stays here.
                if (static_cast<size_t>(std::ranges::count(path, '.')) == e->module_segments) {
                    Type owner{path};
                    owner.args = e->type_args;
                    ResolveType(program, unit, owner, at);
                    if (path.size() < e->text.size() && !e->type_args->empty()) {
                        const auto member = e->text.substr(path.size() + 1);
                        const auto where = IdentifierSpan(
                            s.text, {e->type_args->back().span.end, e->span.end}, member);
                        s.fail("E0100", "unknown member '" + member + "' on type '" + path + "'",
                               where.end ? where : at);
                    }
                }
                s.fail("E0100", "unknown member '" + e->text + "' for these type arguments", at);
            }
            const bool nullary =
                e->kind == Expr::Call && e->args.empty() && e->type_args->size() == 1;
            FailLookup(program, unit, path, at,
                        nullary ? MissingLookup::kNullaryGenericCall : MissingLookup::kFunction);
        }
        if (e->kind != Expr::Name && e->kind != Expr::Call && e->kind != Expr::Initializer) {
            return;
        }
        const auto dot = e->text.find('.');
        if (dot == std::string::npos || char_from_u32(*e) || int_static(*e) || simd_static(*e) ||
            retype_primitive(*e) || raw_view_call(*e)) {
            return;
        }
        const auto root = e->text.substr(0, dot);
        const bool local = scopes.HasLocalRoot(e->text);
        if (e->module_segments) {
            size_t boundary = dot;
            for (size_t i = 1; i < e->module_segments; ++i) {
                boundary = e->text.find('.', boundary + 1);
            }
            if (local) {
                s.fail("E0003", "use '.' for value members; '::' qualifies modules", e->span);
            }
            const auto prefix = e->text.substr(0, boundary);
            const auto member_end = e->text.find('.', boundary + 1);
            const bool explicit_symbol = unit.symbol_paths.contains(e->text.substr(0, member_end));
            if (!ExactModule(program, unit, prefix) && !explicit_symbol) {
                if (ExactModule(program, unit, root) || IsImportedType(unit, prefix) ||
                    IsImportedType(unit, root) ||
                    program.structures->contains(module.name + '.' + root) ||
                    program.enumerations->contains(module.name + '.' + root)) {
                    s.fail("E0003", "use '.' for type members; '::' qualifies imported modules",
                           e->span);
                }
                s.fail(diagnostic_rules::with_subject(
                    s, "E0110", "unknown or unimported module path '" + prefix + "'", e->span,
                    MissingModule{prefix}));
            }
        } else if (!local && !program.structures->contains(module.name + '.' + root) &&
                   !program.enumerations->contains(module.name + '.' + root) &&
                   !IsImportedType(unit, root) && !unit.builtin_types.contains(root) &&
                   module_import(e->text) && qualified_value_end(e->text) == std::string::npos) {
            s.fail("E0003", "module access uses '::', not '.'; migrate this qualified expression",
                   e->span);
        }
    }
    bool module_import(const std::string& name) {
        return FindModuleMember(program, unit, name).has_value();
    }
    void dereference_one(E& e) {
        if (e->type.owned_closure()) {
            s.fail("E0102",
                   "an owned closure " + display(e->type) +
                       " has no readable referent; call it or borrow the closure directly",
                   e->span);
        }
        if (is_owned_interface_type(e->type)) {
            s.fail("E0102",
                   "an owned interface object " + display(e->type) +
                       " has no readable referent; call its methods",
                   e->span);
        }
        if (e->type.interface_reference()) {
            s.fail("E0102",
                   "an interface reference " + display(e->type) +
                       " has no readable referent; call its methods",
                   e->span);
        }
        if (e->type.form == Type::Owner && !e->is_place) {
            auto temporary = make_expr();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = symbols_.FreshId(temporary->span);
            temporary->is_place = temporary->mutable_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
        auto deref = make_expr();
        deref->kind = Expr::Dereference;
        deref->span = e->span;
        deref->type = *e->type.element;
        deref->is_place = true;
        deref->mutable_place = e->type.form == Type::Owner
                                   ? e->mutable_place
                                   : e->type.form == Type::MutableReference && !through_shared(*e);
        deref->args.push_back(std::move(e));
        e = std::move(deref);
    }
    void dereference(E& e) {
        while (e->type.reference() || e->type.form == Type::Owner) {
            dereference_one(e);
        }
    }
    std::pair<const Field*, size_t> field(const Type& type, const std::string& name, Span span,
                                          bool fail_missing = true) {
        auto found = program.structures->find(type.name);
        if (found == program.structures->end()) {
            if (!fail_missing) {
                return {nullptr, 0};
            }
            ProbeMember(program, unit, type, name);
            s.fail("E0102", "type '" + display_type(type) + "' has no fields", span);
        }
        const auto& structure = *found->second;
        if (structure.poisoned) {
            throw Poisoned{};
        }
        if (structure.c_opaque) {
            if (!fail_missing) {
                return {nullptr, 0};
            }
            s.fail("E0607",
                   "c opaque type '" + structure.name +
                       "' has no fields; use its owner library's functions",
                   span);
        }
        if (structure.c_enum) {
            if (!fail_missing) {
                return {nullptr, 0};
            }
            s.fail("E0102",
                   "c enum '" + structure.name + "' has no fields; use '" + structure.name +
                       ".from_raw(value)', its constants and '.raw()'",
                   span);
        }
        if (structure.distinct) {
            if (!fail_missing) {
                return {nullptr, 0};
            }
            // H3.1c (D-C63): no fields, no initializer; the conversions are explicit.
            s.fail("E0102",
                   "distinct type '" + structure.name + "' has no fields; build it with '" +
                       structure.name + ".from_repr(value)' and read it with '.repr()'",
                   span);
        }
        if (structure.module_name != module.name && !structure.public_symbol) {
            s.fail("E0111", "containing type is private to module " + structure.module_name, span);
        }
        for (size_t i = 0; i < structure.fields.size(); ++i) {
            const auto& f = structure.fields[i];
            if (f.name == name) {
                if ((!f.public_symbol || PackageHidden(program, unit, f, structure.module_name)) &&
                    structure.module_name != module.name) {
                    s.fail("E0111",
                           "field '" + name + "' is private to module " + structure.module_name,
                           span);
                }
                return {&f, i};
            }
        }
        if (!fail_missing) {
            return {nullptr, 0};
        }
        ProbeMember(program, unit, type, name);
        if (structure.tuple) {
            const bool digits =
                !name.empty() && std::all_of(name.begin(), name.end(),
                                             [](unsigned char c) { return std::isdigit(c) != 0; });
            s.fail("E0100",
                   digits ? "tuple '" + display_type(type) + "' has no element '." + name +
                                "' (length " + std::to_string(structure.fields.size()) + ")"
                          : "tuple '" + display_type(type) + "' has no field '" + name +
                                "'; access tuple elements by index (e.g. '.0')",
                   span);
        }
        s.fail("E0100", "unknown field '" + name + "' on " + display_type(type), span);
    }
    // `m.C.x.y` (as `m::C.x.y` folds): where `m.C` ends when `m` is a module and `C` one of its
    // constants or statics while `C.x.y` is no member of it; else npos.
    size_t qualified_value_end(const std::string& name) {
        if (name.find('.') == std::string::npos || scopes.HasLocalRoot(name)) {
            return std::string::npos;
        }
        const auto imported = FindModuleMember(program, unit, name);
        if (!imported) {
            return std::string::npos;
        }
        const auto& [target, member] = *imported;
        const auto dot = member.find('.');
        if (dot == std::string::npos || FindConstant(*target, member)) {
            return std::string::npos;
        }
        const auto base = member.substr(0, dot);
        const bool value = FindConstant(*target, base) ||
                           std::ranges::any_of(target->globals, [&](const auto& g) {
                               return g.is_static && g.name == base;
                           });
        return value ? name.size() - member.size() + dot : std::string::npos;
    }
    std::pair<Module*, std::string> qualified(const std::string& name, Span span) {
        auto dot = name.find('.');
        auto alias = name.substr(0, dot);
        for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
            if (i->contains(alias)) {
                s.fail("E0102", "binding '" + alias + "' is not a module", span);
            }
        }
        auto imported = FindModuleMember(program, unit, name);
        if (!imported) {
            ProbeName(program, unit, scopes, symbols_, name);
            if (alias == "memory" && dot != std::string::npos &&
                MemoryLayoutQuery(std::string_view(name).substr(dot + 1))) {
                const auto at = IdentifierSpan(s.text, span, alias);
                s.fail(diagnostic_rules::with_subject(
                    s, "E0110", "unknown module alias 'memory': add `import std::memory;`",
                    at.end ? at : span, MissingModule{alias}));
            }
            s.fail(diagnostic_rules::with_subject(
                s, "E0110", "unknown module alias '" + alias + "'", span, MissingModule{alias}));
        }
        return *imported;
    }
    // A failed signature makes every call silent (D201).
    static Function* usable(Function* function) {
        if (function->poisoned) {
            throw Poisoned{};
        }
        return function;
    }
    // R4-1 (D946): `T.name(..)` / `T.I.name(..)` with T a type parameter of the current fn
    // (owner params included): its bound param, else nullptr (a local `T` wins).
    const GenericParam* static_bound_param(const std::string& name) const {
        const auto dot = name.find('.');
        if (dot == std::string::npos || scopes.HasLocalRoot(name)) {
            return nullptr;
        }
        auto match_in = [&](const GenericParam& p) -> const GenericParam* {
            if (!p.const_type && name.compare(0, dot, p.name) == 0 && p.name.size() == dot) {
                // R4-2: `T.Dev.make(..)` on a bounded projection calls Dev's bound.
                for (const auto& q : p.projections) {
                    if (name.size() > q.name.size() && name.starts_with(q.name) &&
                        name[q.name.size()] == '.') {
                        return &q;
                    }
                }
                return &p;
            }
            return nullptr;
        };
        for (auto it = const_for_params.rbegin(); it != const_for_params.rend(); ++it) {
            if (const auto* hit = match_in(**it)) {
                return hit;
            }
        }
        if (!current_function) {
            return nullptr;
        }
        for (const auto& p : current_function->generics) {
            if (const auto* hit = match_in(p)) {
                return hit;
            }
        }
        return nullptr;
    }
    // R4-11 (D1011): `T.NAME` on a type parameter bounded by an interface declaring `const
    // NAME: X;` is an X whose value each instance takes from its conformance (instances.cpp
    // clone: bound_interface on a Name); `X.NAME` on a local type reads the conformance's
    // constant `X.NAME` like any constant. False when the name is neither. `index` = record
    // the name for the editor (false from hint(), which expression() follows).
    bool associated_constant(Expr& e, bool index = true) {
        const auto dot = e.text.find('.');
        if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos ||
            e.text.find("::") != std::string::npos || scopes.HasLocalRoot(e.text)) {
            return false;
        }
        const auto name = e.text.substr(dot + 1);
        if (const auto* param = static_bound_param(e.text)) {
            const Interface* owner = nullptr;
            const AssociatedConst* declared = nullptr;
            Unit* declared_unit = nullptr;
            for (const auto& [unit_of, interface] : param->interfaces) {
                for (const auto& c : interface->constants) {
                    if (c.name != name) {
                        continue;
                    }
                    if (declared) {
                        s.fail("E0416",
                               "bounds of '" + param->name + "' declare constant '" + name +
                                   "' more than once",
                               e.span);
                    }
                    declared = &c;
                    owner = interface;
                    declared_unit = unit_of;
                }
            }
            if (!declared && std::ranges::any_of(param->interfaces, [&](const auto& bound) {
                    return std::ranges::any_of(bound.second->requirements,
                                               [&](const Function& r) { return r.name == name; });
                })) {
                return false; // a requirement named as a value: the function path decides
            }
            if (!declared) {
                s.fail("E0100",
                       "type parameter '" + param->name + "' has no associated constant '" + name +
                           "': no interface in its bounds declares `const " + name + ": ..;`",
                       e.span);
            }
            if (!declared->resolved) {
                if (active_body_ctx && active_body_ctx->speculative) {
                    DeferNonInstanceTask();
                }
                const auto* scope = ActiveTypeParameters(program);
                SetActiveTypeParameters(program, nullptr);
                struct Restore {
                    Program& program;
                    const std::vector<GenericParam>* scope;
                    ~Restore() {
                        SetActiveTypeParameters(program, scope);
                    }
                } restore{program, scope};
                const_cast<AssociatedConst*>(declared)->resolved =
                    ResolveType(program, *declared_unit, declared->type, declared->span);
            }
            if (index) {
                links_.IndexName(e);
            }
            e.type = *declared->resolved;
            e.bound_interface = owner;
            e.symbol = -1;
            e.link_name = "crux_assoc$" + owner->module_name + '$' + owner->name + '$' + name;
            e.is_place = true;
            e.mutable_place = false;
            return true;
        }
        const Constant* found = FindConstant(module, e.text);
        if (!found) {
            return false;
        }
        if (found->poisoned) {
            throw Poisoned{};
        }
        WarnConstantDeprecated(program, unit, s, &unit, *found, e.span);
        if (index) {
            links_.IndexName(e);
        }
        if (static_view_literal(*found)) {
            view_constant_use(e, *found);
            return true;
        }
        e.type = found->type;
        e.symbol = found->symbol;
        e.constant = found->expr->constant;
        e.floating_constant = found->expr->floating_constant;
        e.link_name = found->link_name;
        e.is_place = true;
        e.mutable_place = false;
        return true;
    }
    // D1113: `f32.from_bits(b)` = a static fn a module declares on a scalar type (`pub fn
    // f32.from_bits(..)` in std::math), found in this module or an imported one (as impl_method
    // scans); none -> nullptr and the dotted name stays a module path. Two homes = E0101.
    Function* scalar_static(const std::string& name, Span span) {
        const auto dot = name.find('.');
        if (dot == std::string::npos || name.find('.', dot + 1) != std::string::npos ||
            scopes.HasLocalRoot(name)) {
            return nullptr;
        }
        const Type root{name.substr(0, dot)};
        if (!root.integer() && !root.floating() && root != Type{"bool"} && !root.character()) {
            return nullptr;
        }
        std::vector<Module*> homes{&module};
        for (const auto& [alias, index] : unit.imports) {
            homes.push_back(&program.units[index]->module);
        }
        for (const auto& [sym_name, sym] : unit.imported_symbols) {
            homes.push_back(&program.units[sym.unit]->module);
        }
        Function* match = nullptr;
        const Module* match_home = nullptr;
        const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
        for (auto* home : homes) {
            auto visit = [&](Function& f) {
                if (f.name != name || f.receiver || &f == match ||
                    (home != &module && !f.public_symbol)) {
                    return;
                }
                if (match) {
                    s.fail("E0101",
                           "function '" + name + "' is ambiguous: declared in modules " +
                               match_home->name + " and " + home->name,
                           span);
                }
                match = &f;
                match_home = home;
            };
            if (ci) {
                for (Function* f : ci->FunctionsNamed(home, name)) {
                    if (DeclarationIndex::IsDeclaredFunction(*home, f)) {
                        visit(*f);
                    }
                }
            } else {
                for (auto& f : home->functions) {
                    visit(f);
                }
            }
        }
        return match;
    }
    Function* find_function(const std::string& name, Span span) {
        // A type param shadows a same-named global type (like a local `T`): checked first.
        const auto* param = static_bound_param(name);
        if (!param) {
            if (const auto found = functions.find(name); found != functions.end()) {
                return usable(found->second);
            }
        }
        if (param) {
            // R4-1 (D946): a requirement called on the type parameter, static dispatch.
            const auto member = name.substr(param->name.size() + 1);
            const auto dot = member.find('.');
            return bound_method(param->type,
                                dot == std::string::npos ? member : member.substr(dot + 1), span,
                                dot == std::string::npos ? nullptr : &member);
        }
        if (name.find('.') == std::string::npos) {
            const auto* symbol = FindImportedSymbol(unit, name);
            if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                return nullptr;
            }
        }
        if (auto* scalar = scalar_static(name, span)) {
            return usable(scalar);
        }
        auto [target, member] = qualified(name, span);
        // D726: a foreign qualified member by its key (`m::Vec3.Mul<f32>.mul`); the owner
        // type is the text before the qualifier.
        const Function* keyed = nullptr;
        if (std::ranges::count(member, '.') >= 2) { // `Owner.Qualifier.m`
            for (const auto& f : target->functions) {
                if (f.conformance_qualifier && qualified_member_name(f) == member) {
                    keyed = &f;
                }
            }
        }
        if (member.find('.') != std::string::npos) {
            // A generic struct's method (`m::Pair<u8>.make()`, D476): the bare template is no
            // type, so only its visibility checks (the method's own E0111 below).
            Module* owner = nullptr;
            const auto suffix = keyed ? member.substr(keyed->name.rfind('.')) : std::string();
            const auto prefix = keyed && name.ends_with(suffix)
                                    ? name.substr(0, name.size() - suffix.size())
                                    : name.substr(0, name.find_last_of('.'));
            if (auto [generic, generic_enum] = FindTemplate(program, unit, prefix, &owner);
                generic || generic_enum) {
                if ((generic ? generic->module_name : generic_enum->module_name) != module.name &&
                    !(generic ? generic->public_symbol : generic_enum->public_symbol)) {
                    s.fail("E0111", (generic ? "struct '" : "enum '") + prefix + "' is private",
                           span);
                }
            } else {
                ResolveType(program, unit, Type{prefix}, span);
            }
        }
        const auto* body_index =
            program.check_index ? program.check_index->BodyDeclarations() : nullptr;
        if (!keyed && body_index) {
            for (Function* fp : body_index->FunctionsNamed(target, member)) {
                // Only match functions from target->functions (not synthesized_methods),
                // preserving exact find_function semantics.
                if (DeclarationIndex::IsDeclaredFunction(*target, fp)) {
                    if (target != &module && !fp->public_symbol) {
                        s.fail(diagnostic_rules::with_subject(
                            s, "E0111",
                            "function '" + name + "' is private to module " + target->name,
                            span, PrivateDeclaration{target->name, fp->name, fp->span}));
                    }
                    RequireVisibleMember(program, unit, *target, fp->name, name, span);
                    return usable(fp);
                }
            }
            return nullptr;
        }
        for (auto& f : target->functions) {
            if (keyed ? &f == keyed : f.name == member) {
                if (target != &module && !f.public_symbol) {
                    s.fail(diagnostic_rules::with_subject(
                        s, "E0111", "function '" + name + "' is private to module " + target->name,
                        span, PrivateDeclaration{target->name, f.name, f.span}));
                }
                RequireVisibleMember(program, unit, *target, f.name, name, span);
                return usable(&f);
            }
        }
        return nullptr;
    }
    // R4c c3 (D115): `value.m(..)` on a type parameter: only its bounds give methods. The
    // requirement's signature with Self = the parameter, synthesized once per (param, name).
    std::map<std::pair<const GenericParam*, std::string>, std::unique_ptr<Function>> bound_methods;
    std::vector<std::unique_ptr<Function>> dyn_methods; // R4d d1: `&I` call callees
    Type bound_signature_type(const Type& want, const Type& self, Unit& owner, Span span,
                              const Interface* bound = nullptr) {
        if (want.form == Type::Named && want.name == "Self") {
            return self;
        }
        if (want.form == Type::Named && want.name.starts_with("Self.")) {
            // D475: `Self.Name` on a parameter `T` is the projection `T.Name` (the interface
            // check already proved Name is one of its associated types).
            const auto name = want.name.str().substr(5);
            if (name == "Output" && OutputIsSelf(program, bound)) {
                return self; // D740: an operator bound's Output is T
            }
            if (name.ends_with(".Op") && bound) {
                const auto method = std::string_view(name).substr(0, name.size() - 3);
                for (const auto& r : bound->requirements) {
                    if (r.name == method && r.async_function) {
                        return projection_type(
                            self, name, AsyncRequirementBorrows(program, &owner, *bound, r));
                    }
                }
            }
            const bool borrows = bound && std::ranges::any_of(bound->types, [&](const auto& a) {
                                     return a.name == name && a.ref;
                                 });
            const bool copies = bound && std::ranges::any_of(bound->types, [&](const auto& a) {
                                    return a.name == name && associated_copies(a);
                                });
            bool plain_proj = false;
            bool share_proj = false;
            bool transfer_proj = false;
            bool reload_safe_proj = false;
            if (bound) {
                for (const auto& a : bound->types) {
                    if (a.name != name) {
                        continue;
                    }
                    if (const auto* b = AssociatedTypeBound(program, owner, a)) {
                        plain_proj = plain_proj || b->plain_bound;
                        share_proj = share_proj || b->share_bound;
                        transfer_proj = transfer_proj || b->transfer_bound;
                        reload_safe_proj = reload_safe_proj || b->reload_safe_bound;
                    }
                }
            }
            return projection_type(self, name, borrows, copies, plain_proj, share_proj,
                                   transfer_proj, reload_safe_proj);
        }
        if (want.form == Type::Named && want.args && MentionsRequirementSelf(want)) {
            return ResolveSelfArgs(program, owner, bound, want, self,
                                     span); // `Poll<Self.Output>`
        }
        if (want.form == Type::Named || !(want.element && MentionsRequirementSelf(want))) {
            return ResolveType(program, owner, want, span);
        }
        auto element = bound_signature_type(*want.element, self, owner, span, bound);
        if (want.form == Type::Result) {
            return Type::result(std::move(element),
                                bound_signature_type(*want.error, self, owner, span, bound));
        }
        if (want.form == Type::Array) {
            // RF2.d.7 (F-047): `Slice<Self.Item>` / `Self.Item[N]` (requirement_type refused a
            // bare `Self` element); the length folds in the interface's unit.
            if (want.length != Type::unsized && want.length_expr) {
                return ResolveArrayType(program, owner, std::move(element), *want.length_expr,
                                          nullptr);
            }
            return Type::array(std::move(element), want.length);
        }
        return Type::compose(want.form, std::move(element));
    }
    static bool MentionsRequirementSelf(const Type& t) {
        return SpellsSelf(t);
    }

    // A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
    // requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
    // input), found on the synthesized parameters. Requirements carry only the written names,
    // never resolved indices, so the call site must resolve them or its loans fall on `self`.
    // D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
    static bool carried_projection(const Type& result, const std::string& param) {
        if (result.form == Type::Optional && result.element) {
            return carried_projection(*result.element, param);
        }
        const auto parts = projection_parts(result);
        return parts && parts->first == param && result.borrow_parameter();
    }
    static void requirement_borrow_sources(Function& f, const Function& requirement) {
        if (!f.result.contains_borrow() && !requirement.async_function) {
            return;
        }
        const auto index_of = [&](const std::string& name) -> std::optional<size_t> {
            for (size_t i = 0; i < f.parameters.size(); ++i) {
                if (f.parameters[i].name == name) {
                    return i;
                }
            }
            return std::nullopt;
        };
        if (!requirement.borrow_from.empty()) {
            f.borrow_source = index_of(requirement.borrow_from);
            std::vector<size_t> more;
            for (const auto& name : requirement.borrow_from_more) {
                if (const auto i = index_of(name)) {
                    more.push_back(*i);
                }
            }
            if (!more.empty()) {
                f.borrow_sources_more =
                    std::make_shared<const std::vector<size_t>>(std::move(more));
            }
        }
        if (f.borrow_source) {
            return;
        }
        // L-OWN.7: without `from`, methods default to `self` (except async requirements, whose
        // operation frame holds every borrowed input), and non-receiver requirements default to
        // the union of all borrowed parameters.
        if (!requirement.async_function && f.receiver && !f.parameters.empty() &&
            f.parameters[0].type.contains_borrow()) {
            f.borrow_source = 0;
            return;
        }
        std::vector<size_t> more;
        for (size_t i = 0; i < f.parameters.size(); ++i) {
            if (f.parameters[i].type.contains_borrow()) {
                if (!f.borrow_source) {
                    f.borrow_source = i;
                } else {
                    more.push_back(i);
                }
            }
        }
        if (!more.empty()) {
            f.borrow_sources_more = std::make_shared<const std::vector<size_t>>(std::move(more));
        }
    }
    // `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
    // and two bounds giving an unqualified `T.name` / `x.name` are E0416.
    Function* bound_method(const Type& type, const std::string& name, Span span,
                           const std::string* qualified = nullptr, bool fail_missing = true) {
        const GenericParam* param = nullptr;
        for (auto it = const_for_params.rbegin(); it != const_for_params.rend(); ++it) {
            if ((*it)->name == type.name) {
                param = *it;
                break;
            }
        }
        if (!param && current_function) {
            EachNamedParameter(&current_function->generics, type.name.str(),
                                 [&](const GenericParam& p) { param = &p; });
        }
        if (!param) {
            if (!fail_missing) {
                return nullptr;
            }
            s.fail("E0102", "type parameter '" + type.name + "' has no methods here", span);
        }
        auto& slot = bound_methods[{param, qualified ? *qualified : name}];
        if (slot) {
            return slot.get();
        }
        const Function* requirement = nullptr;
        const Interface* bound = nullptr;
        Unit* owner = nullptr;
        const std::vector<Type>* written = nullptr; // D737: the bound's interface args
        const std::string interface_name =
            qualified ? qualified->substr(0, qualified->size() - name.size() - 1) : std::string();
        bool named = false;
        for (size_t j = 0; j < param->interfaces.size(); ++j) {
            const auto& [unit_of, interface] = param->interfaces[j];
            if (qualified && interface->name != interface_name) {
                continue;
            }
            named = true;
            for (const auto& r : interface->requirements) {
                if (r.name != name) {
                    continue;
                }
                if (requirement) {
                    // R4-1 slice 2: one rule for `T.name(..)` and `x.name(..)` (old value form:
                    // E0101 "rename one"); the qualified calls take the receiver as an argument.
                    std::string message = "bounds of '";
                    message.append(param->name).append("' declare '").append(name);
                    message.append("' more than once; call '").append(param->name).append(".");
                    message.append(bound->name).append(".").append(name).append("(..)' or '");
                    message.append(param->name).append(".").append(interface->name);
                    message.append(".").append(name).append("(..)'");
                    s.fail("E0416", message, span);
                }
                requirement = &r;
                bound = interface;
                owner = unit_of;
                written = j < param->interface_args.size() ? &param->interface_args[j] : nullptr;
            }
        }
        if (qualified && !named) {
            if (!fail_missing) {
                return nullptr;
            }
            s.fail("E0102",
                   "type parameter '" + param->name + "' has no bound '" + interface_name + "'",
                   span);
        }
        if (!requirement) {
            if (!fail_missing) {
                return nullptr;
            }
            s.fail("E0102",
                   "type parameter '" + param->name + "' has no method '" + name +
                       "': add a bound whose interface declares it",
                   span);
        }
        auto f = std::make_unique<Function>();
        f->name = param->name + '.' + (qualified ? *qualified : name);
        f->link_name = "crux_bound$" + module.name + '$' + param->name + '$' + name;
        f->bound_interface = bound;
        if (written && !written->empty()) {
            f->bound_arguments = std::make_shared<const std::vector<Type>>(*written);
        }
        f->span = requirement->span;
        f->receiver = !requirement->parameters.empty() && requirement->parameters[0].name == "self";
        f->unsafe_function = requirement->unsafe_function;
        f->public_symbol = true;
        {
            // Requirement types are the interface module's: no type parameter of ours there.
            const auto* scope = ActiveTypeParameters(program);
            SetActiveTypeParameters(program, nullptr);
            struct Restore {
                Program& program;
                const std::vector<GenericParam>* scope;
                ~Restore() {
                    SetActiveTypeParameters(program, scope);
                }
            } restore{program, scope};
            // c7 slice 3: a bound's omitted interface args are its defaults (`Rhs = Self`);
            // c7 slice 5 (D737): a written one (`Mul<f32>`) is already resolved here.
            // H9.3d: a part naming no interface parameter resolves whole, so `ID2D1Image*?` is
            // a pointer (its opaque pointee alone is no value: E0607).
            std::function<bool(const Type&)> names_generic = [&](const Type& t) {
                const bool named = std::ranges::any_of(
                    bound->generics, [&](const GenericParam& g) { return t.name == g.name; });
                return named || (t.element && names_generic(*t.element)) ||
                       (t.error && names_generic(*t.error)) ||
                       (t.params && std::ranges::any_of(*t.params, names_generic)) ||
                       (t.args && std::ranges::any_of(*t.args, [&](const TypeArgument& a) {
                            return names_generic(a.type);
                        }));
            };
            std::function<Type(const Type&)> defaults = [&](const Type& t) -> Type {
                if (t.form != Type::Named && !names_generic(t)) {
                    return bound_signature_type(t, param->type, *owner, span, bound);
                }
                if (t.form == Type::Named) {
                    for (size_t i = 0; i < bound->generics.size(); ++i) {
                        const auto& g = bound->generics[i];
                        if (t.name != g.name) {
                            continue;
                        }
                        if (written && i < written->size()) {
                            return (*written)[i];
                        }
                        if (g.default_type) {
                            return bound_signature_type(*g.default_type, param->type, *owner, span,
                                                        bound);
                        }
                    }
                    return bound_signature_type(t, param->type, *owner, span, bound);
                }
                if (!t.element) {
                    return bound_signature_type(t, param->type, *owner, span, bound);
                }
                if (t.signature_leaf()) { // H9.3d: `(extern C fn(void*?))?` keeps its params
                    return t.map_signature(defaults);
                }
                auto element = defaults(*t.element);
                if (t.form == Type::Result) {
                    return Type::result(std::move(element), defaults(*t.error));
                }
                if (t.form == Type::Array) {
                    return rebuild_array_type(std::move(element), t);
                }
                return Type::compose(t.form, std::move(element));
            };
            for (const auto& p : requirement->parameters) {
                auto copy = p;
                copy.type = defaults(p.type);
                f->parameters.push_back(std::move(copy));
            }
            if (requirement->async_function) {
                const bool op_borrows =
                    bound && AsyncRequirementBorrows(program, owner, *bound, *requirement);
                f->result = projection_type(param->type, requirement->name + ".Op", op_borrows);
            } else {
                f->result =
                    bound_signature_type(requirement->result, param->type, *owner, span, bound);
            }
        }
        // c7 slice 4: a returned borrow (`index(self: &Self, ..): &Self.Output`) comes from
        // the requirement's `from` or its borrowed receiver, like a module fn's (E0204 rule).
        requirement_borrow_sources(*f, *requirement);
        // DF.3b slice 8 (D770): a `Self.X` (X `ref`) result of a `&Self` / `&mut Self` receiver
        // lies in the loans the receiver's referent holds: D761 makes every impl `from
        // self.field` (never the receiver borrow), so two live items need no receiver loan.
        if (!requirement->async_function && f->borrow_source == 0 && f->receiver &&
            !f->borrow_sources_more && f->parameters[0].type.reference() &&
            f->parameters[0].type.element->form == Type::Parameter &&
            carried_projection(f->result, f->parameters[0].type.element->name.str())) {
            f->borrow_carried = true;
        }
        f->replaces_parameters.assign(f->parameters.size(), false);
        links_.RecordRequirement(f.get(), owner, requirement);
        slot = std::move(f);
        return slot.get();
    }
    // R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
    // interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
    // receiver, no generics of its own, no other `Self` in the signature.
    static std::string dyn_refusal(const Function& r) {
        if (r.async_function) {
            return "is `async fn` (returns an unboxed operation type per implementor; "
                   "use a generic bound or `std::task::erased::ErasedOp`)";
        }
        if (r.parameters.empty() || r.parameters[0].name != "self") {
            return "has no `self` receiver (call it on a type: `T.Iface." + r.name + "(..)`)";
        }
        const auto& receiver = r.parameters[0].type;
        if (!receiver.reference() || !receiver.element || receiver.element->form != Type::Named ||
            receiver.element->name != "Self") {
            return "takes `self` by value (an interface reference only borrows)";
        }
        if (!r.generics.empty()) {
            return "is generic";
        }
        for (size_t i = 1; i < r.parameters.size(); ++i) {
            if (MentionsRequirementSelf(r.parameters[i].type)) {
                return "mentions `Self` in a parameter";
            }
        }
        if (MentionsRequirementSelf(r.result)) {
            return "returns `Self`";
        }
        return {};
    }
    Unit& interface_unit(const Interface& interface) {
        for (auto& u : program.units) {
            if (u->module.name == interface.module_name) {
                return *u;
            }
        }
        throw std::logic_error("internal error: interface without a module");
    }
    // R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
    // the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
    Function* dyn_method(const Type& receiver, const std::string& name, Span span) {
        if (receiver.element->fn_interface()) {
            s.fail("E0102",
                   display(receiver) + " has no method '" + name + "'; call the closure as `f(..)`",
                   span);
        }
        const Interface* interface = InterfaceOf(program, *receiver.element);
        if (!interface) {
            throw std::logic_error("internal error: interface reference without an interface");
        }
        const Function* requirement = nullptr;
        int slot = -1;
        for (size_t i = 0; i < interface->requirements.size(); ++i) {
            if (interface->requirements[i].name == name) {
                requirement = &interface->requirements[i];
                slot = static_cast<int>(i);
            }
        }
        const std::string shown = display(*receiver.element);
        if (!requirement) {
            s.fail("E0102", "interface '" + shown + "' has no method '" + name + "'", span);
        }
        if (const auto why = dyn_refusal(*requirement); !why.empty()) {
            s.fail("E0421",
                   "method '" + name + "' of interface '" + shown + "' " + why +
                       ", so it is not callable through `&" + shown + "` (spec 11 Object safety)",
                   span);
        }
        if (requirement->parameters[0].type.form == Type::MutableReference &&
            receiver.form != Type::MutableReference) {
            s.fail("E0102",
                   "method '" + name + "' takes `self: &mut Self`; call it through `&mut " + shown +
                       "`",
                   span);
        }
        for (const auto& made : dyn_methods) {
            if (made->dyn_interface == interface && made->dyn_slot == slot &&
                made->parameters[0].type == receiver) {
                return made.get(); // hints and the checked call share one callee
            }
        }
        auto f = std::make_unique<Function>();
        f->name = shown + '.' + name;
        f->dyn_interface = interface;
        f->dyn_slot = slot;
        f->span = requirement->span;
        f->receiver = true;
        f->unsafe_function = requirement->unsafe_function;
        f->public_symbol = true;
        {
            const auto* scope = ActiveTypeParameters(program);
            SetActiveTypeParameters(program, nullptr);
            struct Restore {
                Program& program;
                const std::vector<GenericParam>* scope;
                ~Restore() {
                    SetActiveTypeParameters(program, scope);
                }
            } restore{program, scope};
            Unit& owner = interface_unit(*interface);
            for (size_t i = 0; i < requirement->parameters.size(); ++i) {
                auto copy = requirement->parameters[i];
                copy.type = i == 0 ? receiver : ResolveType(program, owner, copy.type, span);
                f->parameters.push_back(std::move(copy));
            }
            f->result = ResolveType(program, owner, requirement->result, span);
        }
        requirement_borrow_sources(*f, *requirement);
        f->replaces_parameters.assign(f->parameters.size(), false);
        // Hover / go-to-definition link the dynamic call to the requirement, like a bound call.
        links_.RecordRequirement(f.get(), &interface_unit(*interface), requirement);
        dyn_methods.push_back(std::move(f));
        return dyn_methods.back().get();
    }
    // A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
    Function* any_method(const Type& receiver, const std::string& name, Span span) {
        return receiver.interface_reference() ? dyn_method(receiver, name, span)
                                              : find_method(receiver, name, span);
    }
    // CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
    // fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
    Function* method_or_field(const Type& receiver, const std::string& name, Span span,
                              const Field** field, bool fail_missing = true) {
        *field = nullptr;
        // A hint sees the original &&I. The checked call already reads the inner
        // interface reference before lookup, so use the same dynamic method here.
        if (receiver.form == Type::SharedReference && receiver.element &&
            receiver.element->form == Type::SharedReference &&
            receiver.element->interface_reference()) {
            return dyn_method(*receiver.element, name, span);
        }
        if (receiver.interface_reference()) {
            return dyn_method(receiver, name, span);
        }
        if (is_owned_interface_type(receiver) && !receiver.owned_closure()) {
            return dyn_method(Type::compose(Type::MutableReference, *receiver.element), name, span);
        }
        struct Restore {
            const Field**& probe;
            const Field** saved;
            ~Restore() {
                probe = saved;
            }
        } restore{callable_field_probe, callable_field_probe};
        callable_field_probe = field;
        Function* f = find_method(receiver, name, span, fail_missing);
        if (f) {
            *field = nullptr;
        }
        return f;
    }
    // R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
    // `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
    // env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
    // through like any `&I` (src/borrow), so the env stays borrowed while the ref lives.
    void fn_interface_coercion(E& e, const Type& target) {
        const Type& sig = *target.element;
        const Type concrete = e->type.fn_pointer() ? e->type : *e->type.element;
        const std::string mismatch = "expected " + display(target) + ", found " + display(e->type);
        const auto found = program.structures->find(concrete.name.str());
        const auto same_signature = [&](const std::vector<Type>& params, const Type& returns) {
            bool same = params.size() == sig.params->size() && returns == *sig.element;
            for (size_t i = 0; same && i < params.size(); ++i) {
                same = params[i] == (*sig.params)[i];
            }
            if (!same) {
                s.fail("E0423", mismatch + ": the signature differs", e->span);
            }
        };
        const auto erased_cast = [&](std::string_view link) {
            auto cast = make_expr();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->link_name = link;
            // A `&mut` place (`f: &mut F` passed on) is not copyable: reborrow it as `&mut *f`
            // like any `&mut` argument, so the source stays usable after the call.
            if (e->type.form == Type::MutableReference &&
                (e->kind == Expr::Name || (e->kind == Expr::Member && e->is_place))) {
                auto dereference = make_expr();
                dereference->kind = Expr::Dereference;
                dereference->span = e->span;
                dereference->type = *e->type.element;
                dereference->is_place = true;
                dereference->mutable_place = true;
                const Type reference = e->type;
                dereference->args.push_back(std::move(e));
                auto borrow = make_expr();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = dereference->span;
                borrow->type = reference;
                borrow->args.push_back(std::move(dereference));
                e = std::move(borrow);
            }
            cast->args.push_back(std::move(e));
            e = std::move(cast);
        };
        const auto exclusive = [&] {
            if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
                s.fail("E0423", mismatch + ": a shared reference cannot give exclusive access",
                       e->span);
            }
        };
        const auto check_transfer = [&](const Type& checked) {
            if (sig.fn_interface_transfer() &&
                !MarkerType(program, checked, MarkerKind::kTransfer)) {
                const std::string tail =
                    MarkerFailureTail(program, checked, MarkerKind::kTransfer);
                s.fail("E0423",
                       mismatch + ": closure captures do not implement `Transfer`" +
                           (tail.empty() ? std::string{} : " (" + tail + ")"),
                       e->span);
            }
        };
        // Borrow an already erased owner just like a direct call (D753). The Cast keeps
        // the loan on the owner and loads its {env, vtable} pair without moving the box.
        if (concrete.owned_closure() && target.reference()) {
            const auto& owned = *concrete.element;
            if (owned.fn_interface_once() && !sig.fn_interface_once()) {
                s.fail("E0423", mismatch + ": FnOnce consumes its closure; pass it by value",
                       e->span);
            }
            if (owned.fn_interface_mutable() && !sig.fn_interface_mutable() &&
                !sig.fn_interface_once()) {
                s.fail("E0423", mismatch + ": FnMut needs exclusive access; use `&mut FnMut(..)`",
                       e->span);
            }
            exclusive();
            same_signature(*owned.params, *owned.element);
            if (sig.fn_interface_transfer() && !owned.fn_interface_transfer()) {
                s.fail("E0423", mismatch + ": the closure does not implement `Transfer`", e->span);
            }
            if (sig.fn_interface_once()) {
                if (e->kind != Expr::Borrow || e->args.empty() ||
                    (e->args[0]->kind != Expr::Name && e->args[0]->kind != Expr::Temporary) ||
                    e->args[0]->symbol < 0) {
                    s.fail("E0423",
                           mismatch + ": coerce directly from a closure binding (`&mut f`)",
                           e->span);
                }
                erased_cast(ref_once_vtable);
                e->field_names = {owned.fn_interface_once() ? "1" : "0"};
                return;
            }
            erased_cast({});
            return;
        }
        // d3 slice 6 (D754): a bounded `&F` / `&mut F` -> `&Fn` / `&mut FnMut`. The vtable
        // depends on F, so the Cast stays open (empty link_name) and each instance fills it
        // (Instantiator::fn_vtable).
        if (concrete.form == Type::Parameter && fn_bounded(concrete)) {
            const auto& bound = *fn_bounded(concrete);
            if (target.form == Type::Owner || bound.fn_bound_once ||
                (bound.fn_bound_mutable && !sig.fn_interface_mutable())) {
                s.fail("E0423",
                       mismatch + ": a `" + concrete.name.str() + ": " +
                           (bound.fn_bound_once ? "FnOnce" : "FnMut") +
                           "` parameter may need exclusive or consuming access; take it as `" +
                           (bound.fn_bound_once ? "f: F` and call it" : "&mut FnMut(..)`"),
                       e->span);
            }
            exclusive();
            same_signature(*bound.fn_signature->params, *bound.fn_signature->element);
            if (sig.fn_interface_transfer() && !bound.transfer_bound) {
                s.fail("E0423",
                       mismatch + ": parameter `" + concrete.name.str() + "` lacks `+ Transfer`",
                       e->span);
            }
            erased_cast({});
            return;
        }
        // SA.9: a native `fn(A): R` pointer conforms to `Fn(A): R` (fn_conformance), so `&p` is
        // an `&Fn(A): R` like any `&I` of a conforming type. Its vtable (D754): the data
        // pointer is the pointer's slot; lowering emits a thunk (Backend::GetPointerThunk)
        // that loads it and calls through it.
        if (concrete.fn_pointer()) {
            if (concrete.c_fn_pointer()) {
                s.fail("E0423",
                       mismatch +
                           ": an `extern C fn(..)` pointer does not conform to `Fn`; call it in "
                           "`unsafe`",
                       e->span);
            }
            if (target.form == Type::Owner) {
                same_signature(*concrete.params, *concrete.element);
                if (e->kind == Expr::Name && e->symbol == -1 && !e->link_name.empty()) {
                    const InternedString target_link = e->link_name;
                    erased_cast(static_fn_vtable);
                    e->field_names = {target_link};
                } else {
                    erased_cast(owned_fn_pointer_vtable);
                }
                return;
            }
            exclusive();
            same_signature(*concrete.params, *concrete.element);
            erased_cast(fn_pointer_vtable);
            return;
        }
        if (concrete.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            s.fail("E0423",
                   mismatch + ": only a closure or a `fn(..)` pointer conforms to " +
                       display(target),
                   e->span);
        }
        exclusive();
        check_transfer(concrete);
        const Function& closure = *found->second->closure;
        // d4 slice 4 (D756): a body-FnOnce env meets `own FnOnce(..)` (lowering's GetOnceThunk
        // loads the env from the box as slot 0); every other target needs repeat calls.
        if (found->second->closure_once && !sig.fn_interface_once()) {
            s.fail("E0423",
                   mismatch + ": the closure moves a capture out (FnOnce); call it directly",
                   e->span);
        }
        if (found->second->closure_mutable && !sig.fn_interface_mutable() &&
            !sig.fn_interface_once()) {
            s.fail("E0423",
                   mismatch + ": the closure mutates its captures (FnMut); take it as `" +
                       (target.form == Type::Owner ? "own" : "&mut") + " FnMut(..)`",
                   e->span);
        }
        bool same =
            closure.parameters.size() == sig.params->size() + 1 && closure.result == *sig.element;
        for (size_t i = 1; same && i < closure.parameters.size(); ++i) {
            same = closure.parameters[i].type == (*sig.params)[i - 1];
        }
        if (!same) {
            s.fail("E0423", mismatch + ": the closure's signature differs", e->span);
        }
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        if (target.form == Type::MutableReference && sig.fn_interface_once()) {
            if (!closure.generics.empty()) {
                s.fail("E0901", "`&mut FnOnce(..)` from a generic closure is not implemented",
                       e->span);
            }
            if (e->kind != Expr::Borrow || e->args.empty() ||
                (e->args[0]->kind != Expr::Name && e->args[0]->kind != Expr::Temporary) ||
                e->args[0]->symbol < 0) {
                s.fail("E0423", mismatch + ": coerce directly from a closure binding (`&mut f`)",
                       e->span);
            }
            cast->link_name = ref_once_vtable;
            cast->field_names = {closure.link_name};
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        if (!closure.generics.empty()) {
            // d3 slice 7 (D755): a generic closure's vtable names its instance: the Cast stays
            // open and each instance fills it (Instantiator::fn_vtable); d4 slice 4 (D756):
            // `own Fn(..)` too.
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        cast->link_name = "crux_vt$" + concrete.name.str() + '$' +
                          sig.name.str().substr(0, sig.name.str().find('('));
        cast->field_names = {closure.link_name};
        cast->args.push_back(std::move(e));
        e = std::move(cast);
    }
    // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
    // where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
    // every capture must be a `[move x]` (or a copied value without loans).
    void boxed_closure(E& e, ExpectedType expected, ExpectedType callback_result = {}) {
        if (expected && expected->owned_closure()) {
            callback_result = expected->element.get();
        }
        {
            const bool prev_owning = std::exchange(owning_closure_context, true);
            struct Restore {
                bool& slot;
                bool prev;
                ~Restore() {
                    slot = prev;
                }
            } restore{owning_closure_context, prev_owning};
            expression(e->args[0], {}, callback_result);
        }
        // L-DX.4: a capture-free closure needs no heap box; unwrap to its `fn(..)` value so it
        // coerces to `own Fn..` with null env and zero heap allocations.
        if (e->args[0]->type.fn_pointer()) {
            e = std::move(e->args[0]);
            return;
        }
        const Type env = e->args[0]->type;
        const auto found = program.structures->find(env.name.str());
        if (env.form != Type::Named || found == program.structures->end() ||
            !found->second->closure) {
            s.fail("E0423",
                   "`new fn ..` boxes a capturing closure's env; a closure that captures "
                   "nothing is a `fn(..)` pointer and needs no box",
                   e->span);
        }
        std::string borrowed;
        for (const auto& field : found->second->fields) {
            if (field.type.contains_borrow()) {
                borrowed += (borrowed.empty() ? "'" : ", '") + field.name + "'";
            }
        }
        if (!borrowed.empty()) {
            diagnostic_rules::fail(
                s, diagnostic_rules::storage_boxed_capture, e->span,
                "a boxed closure must own its captures (all-owned rule), but it borrows " +
                    borrowed + "; move them in with `fn [move x, ..]`",
                "box-closure",
                "Keep the closure local or capture owned data that can leave this scope.", {},
                {{"capture", e->args[0]->span, "this closure borrows " + borrowed}});
        }
        // Like any other `new`, the box can be dropped without consuming its
        // payload. Check captured fields before erasing the environment.
        if (env.contains_linear()) {
            diagnostic_rules::fail(
                s, diagnostic_rules::linear_storage, e->span,
                "a boxed closure cannot own a linear capture", "box-closure",
                "Consume the value outside the closure and capture only non-linear data.", {},
                {{"capture", e->args[0]->span, "this closure owns a linear value"}});
        }
        e->type = Type::compose(Type::Owner, env);
    }
    void owned_interface_coercion(E& e, const Type& target) {
        const Type concrete = *e->type.element;
        if (concrete.contains_ref_struct()) {
            diagnostic_rules::fail(s, diagnostic_rules::storage_owned_ref_struct, e->span,
                                   "a ref struct cannot be placed in owned interface storage" +
                                       BorrowedInstanceNote(program, concrete),
                                   "allocate",
                                   "Store an owned value and borrow it locally when needed.");
        } else if (stores_borrow(concrete)) {
            diagnostic_rules::fail(s, diagnostic_rules::storage_owned_borrow, e->span,
                                   "owned interface storage cannot contain borrowed references",
                                   "allocate",
                                   "Store an owned value and borrow it locally when needed.");
        }
        if (concrete.contains_linear()) {
            std::string message = "a linear value cannot be placed in owned interface storage";
            message += LinearConsumeHint(program, concrete);
            diagnostic_rules::fail(
                s, diagnostic_rules::linear_storage, e->span, std::move(message), "allocate",
                "Keep this value outside owned interface storage and consume it explicitly.");
        }
        interface_coercion(e, target);
    }
    // `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
    // data pointer is the box); the source moves into the fat owner.
    void owned_closure_coercion(E& e, const Type& target) {
        if (e->is_place && e->kind == Expr::Name) {
            auto name = make_expr();
            name->kind = Expr::Name;
            name->text = e->text;
            name->span = e->span;
            auto moved = make_expr();
            moved->kind = Expr::Move;
            moved->text = "move";
            moved->span = e->span;
            moved->args.push_back(std::move(name));
            e = std::move(moved);
            expression(e);
        }
        fn_interface_coercion(e, target);
    }
    // R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
    // (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
    // requirement not callable through `&I`, D946). Layout: notes history.md#r4-foundations d1.
    void interface_coercion(E& e, const Type& target) {
        const Interface* interface = InterfaceOf(program, *target.element);
        const Type concrete = *e->type.element;
        const std::string shown = display(*target.element);
        if (!interface) {
            throw std::logic_error("internal error: interface reference without an interface");
        }
        if (target.form == Type::MutableReference && e->type.form != Type::MutableReference) {
            s.fail("E0102",
                   "expected " + display(target) + ", found " + display(e->type) +
                       ": a shared reference cannot give exclusive access",
                   e->span);
        }
        if ((concrete.form != Type::Named && concrete.form != Type::Parameter) ||
            !satisfies(concrete, interface)) {
            s.fail("E0102",
                   "expected " + display(target) + ", found " + display(e->type) + ": " +
                       display(concrete) + " does not implement " + shown,
                   e->span);
        }
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->type = target;
        cast->cast_type = target;
        cast->span = e->span;
        cast->dyn_interface = interface;
        // d1b: `&T` with T a type parameter (or an instance naming one) inside a generic body:
        // the instance clone picks the vtable of the substituted type (empty link_name here).
        // field_names marks each slot: "" = not callable through `&I`, "?" = to resolve.
        if (NeedsSubstitution(concrete)) {
            for (const auto& r : interface->requirements) {
                cast->field_names.emplace_back(dyn_refusal(r).empty() ? "?" : "");
            }
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        // d1b: a generic instance's slots are its template's methods instantiated with the
        // instance's args (dyn_slot_calls); the vtable symbol names the instance type.
        const std::vector<Type>* instance_args = nullptr;
        if (const auto structure = program.structures->find(concrete.name);
            structure != program.structures->end() && structure->second->instance_of) {
            instance_args = &structure->second->instance_args;
        } else if (const auto enumeration = program.enumerations->find(concrete.name);
                   enumeration != program.enumerations->end() && enumeration->second->instance_of) {
            instance_args = &enumeration->second->instance_args;
        }
        std::vector<std::shared_ptr<const InstanceCall>> slot_calls;
        const std::string key = ConformanceKey(program, concrete);
        std::vector<std::string> slots;
        for (const auto& r : interface->requirements) {
            if (!dyn_refusal(r).empty()) {
                slots.emplace_back();
                slot_calls.emplace_back();
                continue;
            }
            const Function* method = nullptr;
            if (auto met = program.conformance_methods.find({interface, key, "", r.name});
                met != program.conformance_methods.end()) {
                method = met->second.first;
            }
            if (!method) {
                method = find_method(concrete, r.name, e->span);
            }
            const size_t owner_params = instance_args ? instance_args->size() : 0;
            if (!method || method->link_name.empty() || method->generics.size() != owner_params ||
                (instance_args && !method->generics.empty() &&
                 method->owner_generics != owner_params)) {
                s.fail("E0901",
                       "method '" + r.name + "' of " + display(concrete) + " for `&" + shown +
                           "` is not implemented yet (a default body or a built-in operator)",
                       e->span);
            }
            if (method->generics.empty()) {
                slots.push_back(method->link_name);
                slot_calls.emplace_back();
                continue;
            }
            auto call = std::make_shared<InstanceCall>();
            call->generic = method;
            call->args = *instance_args;
            slots.push_back(instance_link_name(method->link_name, call->args));
            slot_calls.push_back(std::move(call));
        }
        cast->link_name = "crux_vt$" + (instance_args ? concrete.name.str() : key) + '$' +
                          interface->module_name + '.' + interface->name;
        cast->field_names = std::move(slots);
        if (std::ranges::any_of(slot_calls, [](const auto& c) { return c != nullptr; })) {
            const EffectCaptureScope fx_scope(program);
            if (auto effect = fx_scope.Recorder()) {
                effect->DynamicCall(*interface, concrete, slot_calls);
            }
            cast->dyn_slot_calls =
                std::make_shared<const std::vector<std::shared_ptr<const InstanceCall>>>(
                    std::move(slot_calls));
        }
        cast->args.push_back(std::move(e));
        e = std::move(cast);
    }
    // R4c c3 slice 2 (D115, D459-D461): a call to a generic fn. Each type parameter binds from
    // the explicit `f<..>` arguments, else the expected result type, else the arguments (left to
    // right); each binding must satisfy its bounds. Returns the substituted result type.
    static std::optional<size_t> parameter_index(const Function& f, const Type& t) {
        return GenericParameterIndex(f, t);
    }
    static bool length_mentions_unbound(const Function& f, const Expr& e, const Bindings& bound) {
        if (e.kind == Expr::Name) {
            auto index = parameter_index(f, Type{e.text});
            return index && !bound[*index];
        }
        if (e.kind == Expr::Unary) {
            return length_mentions_unbound(f, *e.args[0], bound);
        }
        if (e.kind == Expr::Binary) {
            return length_mentions_unbound(f, *e.args[0], bound) ||
                   length_mentions_unbound(f, *e.args[1], bound);
        }
        return false;
    }
    bool mentions_unbound(const Function& f, const Type& t, const Bindings& bound) const {
        if (t.form == Type::Parameter) {
            auto index = parameter_index(f, t);
            return index && !bound[*index];
        }
        if (t.traits && t.traits->parametric) {
            auto [_, args] = instance_parts(t);
            return args && std::any_of(args->begin(), args->end(), [&](const Type& arg) {
                       return mentions_unbound(f, arg, bound);
                   });
        }
        if (t.form == Type::Array && t.length_expr &&
            length_mentions_unbound(f, *t.length_expr, bound)) {
            return true;
        }
        return (t.element && mentions_unbound(f, *t.element, bound)) ||
               (t.error && mentions_unbound(f, *t.error, bound));
    }
    // R4c c5: an instance's template and arguments (null for any other type).
    std::pair<const void*, const std::vector<Type>*> instance_parts(const Type& t) const {
        if (t.form != Type::Named || !t.traits) {
            return {};
        }
        static const int tuple_sentinel = 0;
        if (auto found = program.structures->find(t.name); found != program.structures->end()) {
            if (found->second->tuple) {
                return {&tuple_sentinel, &found->second->instance_args};
            }
            if (found->second->instance_of) {
                return {found->second->instance_of, &found->second->instance_args};
            }
        }
        if (auto e = program.enumerations->find(t.name);
            e != program.enumerations->end() && e->second->instance_of) {
            return {e->second->instance_of, &e->second->instance_args};
        }
        return {};
    }
    // Returns `T` when `t` is an instantiated `std::collection::array_list::ArrayList<T>`.
    const Type* array_list_element(const Type& t) const {
        if (t.form != Type::Named || !program.structures) {
            return nullptr;
        }
        const auto it = program.structures->find(t.name);
        if (it == program.structures->end()) {
            return nullptr;
        }
        const Structure* st = it->second;
        const Structure* root = st->instance_of ? st->instance_of : st;
        if (root->module_name == "std.collection.array_list" && root->name == "ArrayList" &&
            st->instance_args.size() == 1) {
            return &st->instance_args[0];
        }
        return nullptr;
    }
    // Binds the unbound parameters `pattern` mentions from `actual`; false on a shape clash or
    // a conflicting earlier binding. `&T` also matches `&mut X` (the call reborrows).
    bool unify(const Function& f, const Type& pattern, const Type& actual, Bindings& bound) {
        if (pattern.form == Type::Parameter) {
            auto index = parameter_index(f, pattern);
            if (!index) {
                return pattern == actual;
            }
            if (projection_parts(pattern)) {
                // `T.Name` binds nothing; the substituted parameter type checks the argument.
                return true;
            }
            if (!bound[*index]) {
                bound[*index] = actual;
                return true;
            }
            return *bound[*index] == actual || match_default_self_types(*bound[*index], actual);
        }
        if (!NeedsSubstitution(pattern)) {
            return true; // checked against the argument by the ordinary rules
        }
        if (pattern.form == Type::Named) {
            // `Pair<T, u8>` against `Pair<i32, u8>`: same template, arguments unify.
            auto [want, want_args] = instance_parts(pattern);
            auto [have, have_args] = instance_parts(actual);
            if (!want || want != have || want_args->size() != have_args->size()) {
                return false;
            }
            for (size_t i = 0; i < want_args->size(); ++i) {
                if (!unify(f, (*want_args)[i], (*have_args)[i], bound)) {
                    return false;
                }
            }
            return true;
        }
        const bool reborrow =
            pattern.form == Type::SharedReference && actual.form == Type::MutableReference;
        if (pattern.form != actual.form && !reborrow) {
            return false;
        }
        // L1444: `&T[N]` / `&mut T[N]` and `&ArrayList<T>` / `&mut ArrayList<T>` coerce to a
        // `Slice<T>` / `SliceMut<T>` view, binding the view's element parameter.
        if (pattern.reference() && pattern.element && pattern.element->form == Type::Array &&
            pattern.element->length == Type::unsized && actual.element &&
            pattern.element->element) {
            if (actual.element->form == Type::Array && actual.element->element) {
                return unify(f, *pattern.element->element, *actual.element->element, bound);
            }
            if (const Type* elem = array_list_element(*actual.element)) {
                return unify(f, *pattern.element->element, *elem, bound);
            }
        }
        if (pattern.form == Type::Array) {
            if (pattern.length == Type::unsized || actual.length == Type::unsized) {
                if (pattern.length != actual.length) {
                    return false;
                }
            } else if (!pattern.length_expr) {
                if (actual.length_expr || pattern.length != actual.length) {
                    return false;
                }
            } else if (pattern.length_expr->kind == Expr::Name) {
                auto index = parameter_index(f, Type{pattern.length_expr->text});
                if (!index) {
                    if (!actual.length_expr || pattern.length_text != actual.length_text) {
                        return false;
                    }
                } else if (!actual.length_expr) {
                    Type inferred{const_argument_text(Wide(actual.length))};
                    if (!bound[*index]) {
                        bound[*index] = std::move(inferred);
                    } else if (*bound[*index] != inferred) {
                        return false;
                    }
                } else if (actual.length_expr->kind == Expr::Name) {
                    const auto* p = ConstParameter(program, actual.length_expr->text);
                    Type inferred = p ? p->type : Type{actual.length_expr->text};
                    inferred.form = Type::Parameter;
                    if (!bound[*index]) {
                        bound[*index] = std::move(inferred);
                    } else if (*bound[*index] != inferred) {
                        return false;
                    }
                } else {
                    const Type substituted = substitute(f, pattern, bound);
                    if (!substituted.length_expr || substituted.length_text != actual.length_text) {
                        return false;
                    }
                }
            } else {
                const Type substituted = substitute(f, pattern, bound);
                if (substituted.length_expr) {
                    if (!actual.length_expr || substituted.length_text != actual.length_text) {
                        return false;
                    }
                } else if (actual.length_expr || substituted.length != actual.length) {
                    return false;
                }
            }
        }
        if (pattern.signature_leaf()) { // RF2.d.2 (F-035): parameters unify pairwise
            if (!actual.signature_leaf() || pattern.params->size() != actual.params->size()) {
                return false;
            }
            for (size_t i = 0; i < pattern.params->size(); ++i) {
                if (!unify(f, (*pattern.params)[i], (*actual.params)[i], bound)) {
                    return false;
                }
            }
        }
        if (pattern.element &&
            (!actual.element || !unify(f, *pattern.element, *actual.element, bound))) {
            return false;
        }
        return !pattern.error || (actual.error && unify(f, *pattern.error, *actual.error, bound));
    }
    // A `fn(A): R` bound signature with the call's inferred args substituted.
    Type substitute_signature(const Function& f, const Type& sig, const Bindings& bound) {
        std::vector<Type> params;
        for (const auto& p : *sig.params) {
            params.push_back(substitute(f, p, bound));
        }
        return Type::function_pointer(std::move(params), substitute(f, *sig.element, bound), false);
    }
    // R4d d3 slice 2 (D747): `argument` meets `F: Fn(sig)` / `FnMut(sig)` when it is a closure
    // type of that signature (an FnMut closure only for FnMut), a plain `fn(sig)` pointer, or an
    // enclosing generic fn's own Fn-bounded parameter of the same signature.
    bool meets_fn_bound(const GenericParam& p, const Type& sig, const Type& argument) {
        return SatisfiesFnBound(program, p, sig, argument,
                                  argument.form == Type::Parameter ? fn_bounded(argument)
                                                                   : nullptr);
    }
    // SA.9 (spec 11): the call-interface conformance of a concrete type. A closure type conforms
    // to `Fn` / `FnMut` / `FnOnce` by its body (D752); a native `fn(A): R` pointer conforms to
    // `Fn(A): R` (so to FnMut and FnOnce too): no conversion rule, the pointer is one more
    // conforming type. An `extern C fn(..)` pointer does not conform.
    std::optional<FnConformance> fn_conformance(const Type& argument) const {
        return ClosureFnConformance(program, argument);
    }
    // The native `fn(..)` signature a conforming closure type or fn pointer carries (D861).
    std::optional<Type> fn_argument_signature(const Type& argument) const {
        if (auto conforms = fn_conformance(argument)) {
            return std::move(conforms->signature);
        }
        return std::nullopt;
    }
    // The enclosing generic fn's Fn-bounded parameter `t` names, else nullptr.
    const GenericParam* fn_bounded(const Type& t) const {
        if (t.form != Type::Parameter || !current_function) {
            return nullptr;
        }
        for (const auto& p : current_function->generics) {
            if (p.name == t.name && p.fn_signature) {
                return &p;
            }
        }
        return nullptr;
    }
    Type substitute(const Function& f, const Type& t, const Bindings& bound) {
        return SubstituteGeneric(program, f, t, bound);
    }
    static std::optional<Span> callable_argument_span(const Expr& call, const Function& f,
                                                      const GenericParam& p) {
        std::optional<Span> use;
        for (size_t j = 0; j < f.parameters.size() && j < call.args.size(); ++j) {
            const auto& param = f.parameters[j].type;
            const auto& type = param.reference() ? *param.element : param;
            if (type.form == Type::Parameter && type.name == p.name) {
                if (use) {
                    return std::nullopt; // Two arguments share the same callable parameter.
                }
                use = call.args[j]->span;
            }
        }
        return use;
    }
    Type substitute_call_result(const Expr& call, const Function& f, const Bindings& bound) {
        const auto void_slots =
            std::ranges::count_if(bound, [](const auto& t) { return t && t->name == "void"; });
        if (void_slots == 0) {
            return substitute(f, f.result, bound);
        }
        std::vector<VoidCallback> callbacks;
        for (const auto& p : f.generics) {
            if (!p.fn_signature || p.fn_signature->element->form != Type::Parameter) {
                continue;
            }
            const auto i = parameter_index(f, *p.fn_signature->element);
            if (i && bound[*i] && bound[*i]->name == "void") {
                const auto use = callable_argument_span(call, f, p);
                callbacks.push_back({*i, use.value_or(call.span), use ? &p : nullptr});
            }
        }
        const auto* owner = callbacks.empty() ? nullptr : FindDeclarationOwner(program, f);
        // A failure inside result substitution has no slot identity. Only
        // name a callback when it is the sole possible source of void.
        const auto* callback =
            callbacks.size() == 1 && void_slots == 1 ? &callbacks.front() : nullptr;
        const VoidResultUse context(program, s, callback ? callback->use : call.span,
                                    callback ? callback->bound : nullptr,
                                    owner ? owner->source : nullptr);
        auto made = substitute(f, f.result, bound);
        if (!program.navigating && !f.builtin) {
            void_calls.push_back(
                {call.instance_call, call.span, std::move(callbacks), context.declaration});
        }
        return made;
    }
    bool satisfies(const Type& type, const Interface* interface) {
        return SatisfiesInterface(program, type, interface);
    }
    Type generic_call(E& e, const Function& f, const std::optional<Type>& expected, bool instance) {
        const bool operands = std::exchange(generic_operator, false); // nested calls: plain
        Bindings bound(f.generics.size());
        if (e->type_args) {
            const auto& written = *e->type_args;
            // D476: args written on the type (`Pair<u8>.make()`) bind the template's params;
            // args on the method (`p.m<T>()`) bind the method's own.
            // L7.3: synthetic `$Fn*` bounds from bare `f: FnMut(..)` params are always inferred.
            const size_t first = e->type_args_on_type ? 0 : f.owner_generics;
            const size_t all_want =
                e->type_args_on_type ? f.owner_generics : (f.generics.size() - f.owner_generics);
            size_t want = 0;
            if (e->type_args_on_type) {
                want = f.owner_generics;
            } else {
                for (size_t gi = f.owner_generics; gi < f.generics.size(); ++gi) {
                    if (!f.generics[gi].name.starts_with("$Fn")) {
                        ++want;
                    }
                }
            }
            const bool bind_all = written.size() == all_want;
            if (!bind_all && written.size() != want) {
                // D459: D115 names an E04xx code, not indexed yet; E0102 until it lands.
                s.fail("E0102",
                       "'" + e->text + "' takes " + std::to_string(want) + " type argument" +
                           (want == 1 ? "" : "s") + (e->type_args_on_type ? " on its type" : "") +
                           ", got " + std::to_string(written.size()),
                       GenericNameSpan(s, *e));
            }
            size_t wi = 0;
            for (size_t slot = first; wi < written.size() && slot < f.generics.size(); ++slot) {
                const auto& param = f.generics[slot];
                if (!bind_all && param.name.starts_with("$Fn")) {
                    continue;
                }
                if (param.const_type) {
                    if (written[wi].resolved) {
                        bound[slot] = written[wi].type;
                    } else {
                        const LocalNames locals = LocalBindingNames(scopes);
                        bound[slot] = ConstTypeArgument(program, unit, param, e->text,
                                                          written[wi], &locals);
                    }
                    ++wi;
                    continue;
                }
                if (written[wi].value) {
                    s.fail("E0102",
                           "type parameter '" + param.name + "' of '" + e->text +
                               "' takes a type, not a constant",
                           written[wi].span);
                }
                const bool uninit_arg =
                    e->type_args_on_type && ((f.method_type && f.method_type->traits &&
                                              f.method_type->traits->never_drops) ||
                                             (f.result.traits && f.result.traits->never_drops));
                const UninitLinearArrayScope uninit_scope(uninit_arg);
                bound[slot] = written[wi].resolved
                                  ? written[wi].type
                                  : ResolveLocalType(program, unit, scopes, written[wi].type, written[wi].span);
                ++wi;
            }
        }
        if (instance && f.owner_generics && !e->args.empty()) {
            // D476: the receiver's instance binds the template's params (`p.m()` on a
            // `Pair<u8, u64>`), seen through references / owners on both sides.
            Type pattern = f.parameters[0].type, told = e->args[0]->type;
            while (pattern.reference() || pattern.form == Type::Owner) {
                pattern = *pattern.element;
            }
            while (told.reference() || told.form == Type::Owner) {
                told = *told.element;
            }
            if (f.sealed_builtin && told.form == Type::Array) {
                told = Type::array(*told.element, Type::unsized); // R5c.1: arrays auto-view
            }
            if (!unify(f, pattern, told, bound)) {
                s.fail("E0102",
                       "receiver of '" + e->text + "' is " + display_type(e->args[0]->type) +
                           ", which does not fit " + display_type(f.parameters[0].type),
                       e->args[0]->span);
            }
        }
        if (expected && mentions_unbound(f, f.result, bound)) {
            // A clash is not an error here: the ordinary result check reports it.
            Bindings trial = bound;
            if (unify(f, f.result, *expected, trial)) {
                bound = std::move(trial);
            }
        }
        std::vector<bool> checked(e->args.size(), false);
        // A bare generic call argument (`make()`) cannot tell its own parameters alone; it waits
        // for the other arguments, then takes the substituted parameter type as its expected one.
        const auto bare_generic_call = [&](const E& arg) {
            if (arg->kind != Expr::Call || arg->type_args ||
                arg->text.find_last_of('.') != std::string::npos) {
                return false;
            }
            const auto* g = find_function(arg->text, arg->span);
            return g && !g->generics.empty() && NeedsSubstitution(g->result);
        };
        const auto infer_from = [&](size_t i, bool deferrable) {
            const Type& pattern = f.parameters[i].type;
            // A method's receiver never mentions the method's own parameters (D468); it is
            // checked as a receiver below.
            if ((instance && i == 0) || !mentions_unbound(f, pattern, bound)) {
                return false;
            }
            // A name, borrow or typed literal tells its type without being checked; anything
            // else (an integer literal, an expression) is checked on its own first.
            Bindings trial = bound;
            struct HintScope {
                bool& flag;
                bool outer;
                explicit HintScope(bool& f) : flag(f), outer(f) {
                    flag = true;
                }
                ~HintScope() {
                    flag = outer;
                }
            };
            std::optional<Type> told;
            {
                HintScope scope(infer_hint);
                told = hint(e->args[i]);
            }
            if (told && unify(f, pattern, *told, trial)) {
                bound = std::move(trial);
            }
            if (!mentions_unbound(f, pattern, bound)) {
                return false;
            }
            if (deferrable && bare_generic_call(e->args[i])) {
                return true;
            }
            // L7.3: an immediate callable parameter (generic `F: Fn..`, `fn(A): R`, `&Fn(A): R`,
            // `own Fn(A): R`) supplies parameter types (and concrete output if bound) to a
            // closure literal. Defer when parameter types or an inferred output are not bound yet.
            std::optional<Type> closure_expected;
            std::optional<Type> callback_result;
            const auto& arg = *e->args[i];
            const bool borrowed = pattern.reference() && arg.kind == Expr::Borrow;
            const auto& value = borrowed ? *arg.args[0] : arg;
            const auto& parameter = borrowed ? *pattern.element : pattern;
            const auto closure_lit = [&](const Expr& v) -> Function* {
                const Expr* target = &v;
                if (target->kind == Expr::New && target->args.size() == 1 && target->args[0]) {
                    target = target->args[0].get();
                }
                if (target->kind == Expr::Name && target->text.starts_with("$closure")) {
                    const auto it = functions.find(target->text);
                    return it != functions.end() && it->second->closure ? it->second : nullptr;
                }
                return nullptr;
            };
            if (Function* cl = closure_lit(value)) {
                const Type* bound_sig = nullptr;
                std::string iface_kind = "Fn";
                if (parameter.form == Type::Parameter) {
                    const auto index = parameter_index(f, parameter);
                    if (index && f.generics[*index].fn_signature) {
                        bound_sig = &*f.generics[*index].fn_signature;
                        iface_kind = f.generics[*index].fn_bound_once      ? "FnOnce"
                                     : f.generics[*index].fn_bound_mutable ? "FnMut"
                                                                           : "Fn";
                    }
                } else if (parameter.fn_pointer() || parameter.fn_interface()) {
                    bound_sig = &parameter;
                } else if ((parameter.reference() || parameter.form == Type::Owner) &&
                           parameter.element && parameter.element->fn_interface()) {
                    bound_sig = parameter.element.get();
                    iface_kind = parameter.element->name.str();
                }
                if (bound_sig && bound_sig->params) {
                    const bool params_unbound =
                        std::ranges::any_of(*bound_sig->params, [&](const Type& pt) {
                            return mentions_unbound(f, pt, bound);
                        });
                    const bool output_unbound =
                        bound_sig->element && mentions_unbound(f, *bound_sig->element, bound);
                    const bool omits_result =
                        cl->infer_closure_result ||
                        (cl->result.form == Type::Named && cl->result.name.empty());
                    if (deferrable && (params_unbound || (omits_result && output_unbound))) {
                        return true;
                    }
                    std::vector<Type> resolved_params;
                    bool any_param_bound = false;
                    for (const auto& sp : *bound_sig->params) {
                        if (!mentions_unbound(f, sp, bound)) {
                            resolved_params.push_back(substitute(f, sp, bound));
                            any_param_bound = true;
                        } else {
                            resolved_params.push_back(Type{""});
                        }
                    }
                    std::optional<Type> resolved_out;
                    if (bound_sig->element && !output_unbound) {
                        resolved_out = substitute(f, *bound_sig->element, bound);
                        callback_result = *resolved_out;
                    }
                    if (any_param_bound || resolved_out || bound_sig->params->empty()) {
                        Type sig_iface =
                            Type::fn_interface_type(iface_kind, std::move(resolved_params),
                                                    resolved_out.value_or(Type{""}));
                        callback_result = std::move(sig_iface);
                        if (!output_unbound &&
                            (parameter.fn_pointer() ||
                             (pattern.form == Type::Owner && pattern.element &&
                              pattern.element->fn_interface()) ||
                             (borrowed && pattern.element && pattern.element->fn_interface()))) {
                            closure_expected = substitute(f, pattern, bound);
                        }
                    }
                }
            }
            expression(e->args[i], closure_expected,
                       callback_result ? ExpectedType(&*callback_result) : ExpectedType{});
            checked[i] = true;
            if (!unify(f, pattern, e->args[i]->type, bound)) {
                s.fail("E0102",
                       "argument " + std::to_string(i + 1) + " of '" + e->text + "' is " +
                           display_type(e->args[i]->type) + ", which does not fit " +
                           display_type(pattern),
                       e->args[i]->span);
            }
            return false;
        };
        std::vector<size_t> deferred;
        for (size_t i = 0; i < e->args.size(); ++i) {
            if (infer_from(i, true)) {
                deferred.push_back(i);
            }
        }
        for (size_t i : deferred) {
            infer_from(i, false);
        }
        // R8.1 (D861): `F: FnOnce(): R` bound to a closure or fn pointer tells the parameters
        // its signature mentions (`spawn(fn (): i32 { .. })` binds R = i32).
        for (size_t i = 0; i < f.generics.size(); ++i) {
            const auto& p = f.generics[i];
            if (p.fn_signature && bound[i] && mentions_unbound(f, *p.fn_signature, bound)) {
                if (const auto told = fn_argument_signature(*bound[i])) {
                    Bindings trial = bound;
                    if (unify(f, *p.fn_signature, *told, trial)) {
                        bound = std::move(trial);
                    }
                }
            }
        }
        for (size_t i = 0; i < f.generics.size(); ++i) {
            if (!bound[i]) {
                // D459: D115 names an E04xx code, not indexed yet.
                s.fail("E0102",
                       std::string("cannot infer ") +
                           (f.generics[i].const_type ? "const" : "type") + " parameter '" +
                           f.generics[i].name + "' of '" + e->text +
                           "'; write it explicitly: " + e->text + "<..>(..)",
                       e->span);
            }
            const auto& p = f.generics[i];
            const Type& argument = *bound[i];
            if (p.const_type) {
                if (IsConstArgument(argument)) {
                    ConstArgRangeCheck(s, p, e->text, const_argument_value(argument), e->span);
                } else if (const auto* enclosing = ConstParameter(program, argument.name.str());
                           enclosing && enclosing->const_type->name != p.const_type->name) {
                    s.fail("E0102",
                           "const parameter '" + p.name + "' of '" + e->text + "' has type " +
                               p.const_type->name + ", got '" + enclosing->name + "' of type " +
                               enclosing->const_type->name,
                           e->span);
                }
                continue;
            }
            const auto unmet = [&](const std::string& bound_name, const char* code,
                                   const std::string& hint = {},
                                   const FnConformance* callback = nullptr) {
                // E0414 = no declared conformance (D568); `Copy` is no impl, so E0102 (D593).
                std::string message;
                if (!callback || !callback->literal) {
                    message = "type ";
                }
                message += display_type(argument);
                if (callback && callback->literal) {
                    const auto kind = callback->once_body      ? "FnOnce"
                                      : callback->mutable_body ? "FnMut"
                                                               : "Fn";
                    message += " with signature ";
                    message += kind;
                    message += display_type(callback->signature).substr(2);
                    if (callback->literal->borrow_from == "self" ||
                        (callback->literal->async_function &&
                         !callback->literal->closure_captures.empty())) {
                        message += " from self";
                    }
                }
                message += " does not implement ";
                message += bound_name;
                if (p.name.starts_with("$Fn")) {
                    message += ", required by callable parameter in '";
                } else {
                    message += ", required by the bound of '";
                    message += p.name;
                    message += "' in '";
                }
                message += e->text;
                message += '\'';
                if (std::string_view(code) == "E0863" || std::string_view(code) == "E0864") {
                    RejectMarkerBound(program, s, e->span, argument, p,
                                        FindDeclarationOwner(program, f), bound_name, "call",
                                        std::move(message), hint + DeclaredBoundHelp(program, f));
                }
                message += BoundFailureTail(program, bound_name, argument);
                message += hint;
                message += DeclaredBoundHelp(program, f);
                if (!callback) {
                    s.fail(code, message, e->span);
                }
                // The argument belongs to the caller. A separately bound literal
                // and a requirement in another module each own their own span.
                const Span use = callable_argument_span(*e, f, p).value_or(e->span);
                Diagnostic diagnostic{code, std::move(message), use, s.locate(use)};
                if (const auto* literal = callback->literal) {
                    const auto* owner = FindDeclarationOwner(program, *literal);
                    if (owner && (owner != &unit || literal->span.start < use.start ||
                                  literal->span.end > use.end)) {
                        diagnostic.related.push_back(
                            {owner->source->locate(literal->span), "closure defined here"});
                    }
                }
                if (const auto* owner = FindDeclarationOwner(program, f)) {
                    diagnostic.related.push_back(
                        {owner->source->locate(p.span), "callable bound declared here"});
                }
                s.fail(std::move(diagnostic));
            };
            // R6a.7 slice 3 (spec 14): a c opaque type has no size or value, so `rd<T>(p: T*)`
            // inferred from a `Tally*` must not bind T to it (the body reads and binds a T).
            if (argument.form == Type::Named && !argument.args) {
                if (const auto opaque = program.structures->find(argument.name);
                    opaque != program.structures->end() && opaque->second->c_opaque) {
                    s.fail("E0607",
                           "c opaque type '" + opaque->second->name +
                               "' has no size or value; it cannot bind type parameter '" + p.name +
                               "' of '" + e->text + "' (use it behind a pointer)",
                           e->span);
                }
            }
            // SA.6: a type parameter argument is Copy when its own declaration says so (Copy or
            // Plain), the rule CheckInstanceBounds uses (`dup<T: Copy>` calling `c.get()`).
            const GenericParam* declared = argument.form == Type::Parameter
                                               ? ScopeTypeParameter(program, argument)
                                               : nullptr;
            if (p.copy_bound &&
                !(declared ? declared->copy_bound || declared->plain_bound : argument.copyable())) {
                unmet("Copy", "E0102");
            }
            if (p.fn_signature) {
                const auto required = substitute_signature(f, *p.fn_signature, bound);
                if (!meets_fn_bound(p, required, argument)) {
                    const auto callback = fn_conformance(argument);
                    unmet(std::string(p.fn_bound_once      ? "FnOnce"
                                      : p.fn_bound_mutable ? "FnMut"
                                                           : "Fn") +
                              display_type(required).substr(2) +
                              (p.fn_bound_lending ? " from self" : ""),
                          "E0414", {}, callback ? &*callback : nullptr);
                }
            }
            if (p.plain_bound && !PlainType(program, argument)) {
                unmet("Plain", "E0832");
            }
            if (p.share_bound && !MarkerType(program, argument, true)) {
                unmet("Share", "E0863");
            }
            if (p.transfer_bound && !MarkerType(program, argument, false)) {
                unmet("Transfer", "E0863");
            }
            if (p.reload_safe_bound && !MarkerType(program, argument, MarkerKind::kReloadSafe)) {
                unmet("ReloadSafe", "E0864");
            }
            if (p.record_bound && !is_meta_record(program, argument) &&
                !is_self_record_ok(argument)) {
                unmet("meta::Record", "E0102");
            }
            if (p.enum_bound && !is_meta_enum(program, argument) && !is_self_enum_ok(argument)) {
                unmet("meta::Enum", "E0102");
            }
            if (p.no_drop_bound && !SatisfiesNoDrop(argument, declared)) {
                unmet("NoDrop", "E0102");
            }
            if (p.owned_bound && !SatisfiesOwned(argument, declared)) {
                unmet("Owned", "E0102");
            }
            // H9.2 (spec 14): a dylib symbol is a C code pointer or a raw data pointer; any other
            // F would read the address as a value of the wrong shape. A parameter argument (a
            // generic body) is checked where its instance is made.
            if (f.foreign_symbol && argument.form != Type::Parameter && !argument.c_fn_pointer() &&
                !argument.pointer()) {
                s.fail("E0872",
                       "type " + display_type(argument) + " cannot be a dylib symbol: '" + e->text +
                           "' takes an `extern C fn(..)` pointer type or a raw pointer "
                           "(`T*` / `const T*`)",
                       e->span);
            }
            if (f.foreign_table && argument.form != Type::Parameter) {
                link_table_check(argument, e->span, e->text);
            }
            if (program.reflect_role(f) == ReflectRole::Query && argument.form != Type::Parameter) {
                reflect_check(argument, e->span);
            }
            // R4-5 slice 3: a closure view type inferred from the expected result
            // (`let f: &mut FnMut(..) = arena.create(fn ..)`) is no value type.
            if (argument.fn_interface()) {
                s.fail("E0901",
                       "a closure type " + display_type(argument) +
                           " cannot be the type argument '" + p.name + "' of '" + e->text +
                           "' (only usable behind `&` / `&mut` / `own`); bind the call's result "
                           "first, then convert it",
                       e->span);
            }
            // D-C216 / D824: a Linear argument needs a `<linear P>` parameter; a plain one may
            // drop or leak it (`Shared.new(move v)` with a `<linear T>` v).
            if (std::optional<std::unordered_set<std::string_view>> seen;
                !p.linear && holds_linear(argument, seen)) {
                s.fail("E0126",
                       "type " + display_type(argument) + " is linear, but '" + p.name + "' in '" +
                           e->text + "' does not admit linear types (declare `<linear " + p.name +
                           ">`)",
                       e->span);
            }
            for (size_t j = 0; j < p.interfaces.size(); ++j) {
                const auto* interface = p.interfaces[j].second;
                const auto& written =
                    j < p.interface_args.size() ? p.interface_args[j] : std::vector<Type>{};
                if (!SatisfiesBound(program, argument, interface, written)) {
                    unmet(BoundDisplay(program, interface, written), "E0414",
                          MissingBoundHint(program, argument, interface));
                }
                CheckOutputIsSelf(program, p, j, argument, "'" + e->text + "'", s, e->span);
            }
            // DF.3a (D122): a borrowed argument needs a `<ref P>` parameter (a plain one may
            // store it anywhere). A closure bound implies `ref` (D122, d3). After the bound
            // checks (D762): an argument that meets no bound reports that first (E0414).
            if (!p.ref && !p.owned_bound && !p.fn_signature && stores_borrow(argument)) {
                RejectBorrowedArgument(program, s, e->span, p, argument, e->text,
                                         FindDeclarationOwner(program, f), true,
                                         callable_argument_span(*e, f, p));
            } else if (!p.ref && p.fn_signature && p.transfer_bound && stores_borrow(argument)) {
                // D861: a Transfer closure bound takes owned closures only.
                std::string message = "closure for '";
                message += p.name;
                message += "' in '";
                message += e->text;
                message += "' borrows its captures, but a Transfer closure may outlive this frame "
                           "(another thread runs it); move them in with `fn [move x, ..]`";
                diagnostic_rules::fail(
                    s, diagnostic_rules::borrow_transfer_capture, e->span, message, "pass-closure",
                    "Pass a closure whose captures own their data for the lifetime of the task.",
                    p.name);
            }
        }
        for (size_t i = 0; i < e->args.size(); ++i) {
            auto want = substitute(f, f.parameters[i].type, bound);
            if (checked[i]) {
                coerce(e->args[i], want);
            } else if (instance && i == 0) {
                receiver(e->args[i], want);
            } else if (operands && want.reference()) {
                // R5c.1 slice 3: `a == b` on a generic instance (`ArrayList<i32>`) passes `b`
                // as `&b`, as the non-generic operator path does.
                if (const auto given = hint(e->args[i]); given && given->reference()) {
                    expression(e->args[i]);
                } else {
                    expression(e->args[i], *want.element);
                }
                receiver(e->args[i], want);
            } else {
                expression(e->args[i], want);
            }
        }
        // R4c c4 (D116): record the instance; a concrete one links by its mangled name now, one
        // inside a generic body (args mention our own parameters) when its clone substitutes.
        auto call = std::make_shared<InstanceCall>();
        call->generic = &f;
        bool concrete = true;
        for (const auto& argument : bound) {
            call->args.push_back(argument.value_or(Type{}));
            concrete = concrete && !NeedsSubstitution(call->args.back());
        }
        if (concrete) {
            e->link_name = instance_link_name(f.link_name, call->args);
            if (!program.navigating && !f.builtin) {
                concrete_generic_calls.push_back({&f, call->args, &unit, e->span});
            }
        } else if (current_function && !current_function->generics.empty() && !program.navigating &&
                   !f.builtin) {
            generic_call_edges.push_back({current_function, &f, call->args});
        }
        {
            const EffectCaptureScope fx_scope(program);
            if (auto effect = fx_scope.Recorder()) {
                effect->FunctionArgs(SummaryEffect::kGenericCall, f, call->args, concrete);
            }
            e->instance_call = std::move(call);
        }
        Type made = substitute_call_result(*e, f, bound);
        if (!NeedsSubstitution(made) && !f.generics.empty()) {
            ValidateInstantiatedBorrowResult(program, s, e->span, f, made);
        }
        // R8.1: `R fails E` with R bound here names a result shape nothing spelled yet
        // (`Result<i32, i32>`); register it so a match on the call finds its enum. Also when it
        // names the caller's own parameters (`JoinHandle<T> fails io::Error` in a generic body:
        // E9000 "invalid map<K, T> key" at the match before r8-3).
        if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
            made = ResolveResultShape(program, unit, made, e->span);
        }
        // H4.2: `Atomic<f32>.new(..)` makes its instance here, with no written `Atomic<f32>`
        // type for make_instance to check (the only way to a value, so E0860 stays complete).
        if (const Structure* atomic = atomic_structure(made)) {
            if (const auto why = AtomicLockFree(program, atomic->instance_args[0]);
                !why.empty()) {
                s.fail("E0860", why, e->span);
            }
        }
        return made;
    }
    // R4c c2 slice 4 (D570): every method of an enum or a primitive comes from an impl. Lookup
    // searches this module, the enum's module and this module's imports (coherence keeps each
    // impl in the interface's or the type's module), never other modules; two matches = E0101.
    Function* impl_method(const Type& type, const std::string& name, Span span,
                          bool allow_miss = false) {
        const auto& base_homes = reexport_homes();
        std::vector<Module*> extra_homes;
        const std::vector<Module*>* homes_ptr = &base_homes;
        if (auto e = program.enumerations->find(type.name); e != program.enumerations->end()) {
            if (e->second->module_name != module.name && !e->second->public_symbol) {
                s.fail("E0111", "containing type is private to module " + e->second->module_name,
                       span);
            }
            std::vector<Module*> enum_homes;
            const auto add_enum_home = [&](Module* m) {
                if (m != &module && std::ranges::find(enum_homes, m) == enum_homes.end()) {
                    enum_homes.push_back(m);
                }
            };
            if (program.check_index) {
                for (Unit* u : program.check_index->Declarations().UnitsNamed(
                         e->second->module_name)) {
                    add_enum_home(&u->module);
                }
            } else {
                for (const auto& u : program.units) {
                    if (u->module.name == e->second->module_name) {
                        add_enum_home(&u->module);
                    }
                }
            }
            const bool already_first =
                enum_homes.empty() || (enum_homes.size() == 1 && base_homes.size() >= 2 &&
                                       base_homes[1] == enum_homes[0]);
            if (!already_first) {
                extra_homes.reserve(base_homes.size() + enum_homes.size());
                extra_homes.push_back(&module);
                for (Module* m : enum_homes) {
                    extra_homes.push_back(m);
                }
                for (Module* h : base_homes) {
                    if (std::ranges::find(extra_homes, h) == extra_homes.end()) {
                        extra_homes.push_back(h);
                    }
                }
                homes_ptr = &extra_homes;
            }
        }
        const auto& homes = *homes_ptr;
        Function* match = nullptr;
        const Module* match_home = nullptr;
        // IS1 A6 slice 3: a statement's qualified members answer `v.m()` like find_method's
        // (D719): only with no plain match, one key -> it, several -> E0416.
        std::vector<Function*> qualified;
        const Module* qualified_home = nullptr;
        const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
        for (auto* home : homes) {
            auto visit_fn = [&](Function& g) {
                const bool target_match =
                    g.method_type &&
                    (*g.method_type == type ||
                     (type.form == Type::Optional && g.method_type->form == Type::Optional &&
                      g.owner_generics == 1) ||
                     (type.form == Type::Result && g.method_type->form == Type::Result &&
                      g.owner_generics == 2));
                if (!g.conformance_statement || !target_match || &g == match) {
                    return;
                }
                if (g.conformance_qualifier) {
                    if (std::ranges::find(qualified, &g) == qualified.end()) {
                        qualified.push_back(&g);
                        qualified_home = qualified_home ? qualified_home : home;
                    }
                    return;
                }
                if (match) {
                    s.fail("E0101",
                           "method '" + name + "' of " + display_type(type) +
                               " is ambiguous: impls in modules " + match_home->name + " and " +
                               home->name,
                           span);
                }
                match = &g;
                match_home = home;
            };
            if (ci) {
                for (Function* g : ci->ImplementationsNamed(home, name)) {
                    visit_fn(*g);
                }
            } else {
                auto scan_impl = [&](auto& list) {
                    for (auto& item : list) {
                        Function& g = [&]() -> Function& {
                            if constexpr (std::is_same_v<std::decay_t<decltype(item)>, Function>) {
                                return item;
                            } else {
                                return *item;
                            }
                        }();
                        if (g.conformance_statement &&
                            std::string_view(g.name).substr(g.name.rfind('.') + 1) == name) {
                            visit_fn(g);
                        }
                    }
                };
                scan_impl(home->functions);
                scan_impl(home->synthesized_methods);
            }
        }
        if (!match && !qualified.empty() && qualified_home) {
            if (auto* f = qualified_candidate(qualified, *qualified_home, display_type(type), name,
                                              span)) {
                note_import_use(qualified_home);
                return usable(f);
            }
        }
        if (!match) {
            if (allow_miss) {
                return nullptr;
            }
            s.fail("E0102", "type '" + display_type(type) + "' has no method '" + name + "'", span);
        }
        if (match_home != &module &&
            (!match->public_symbol || foreign_package_only(*match, *match_home))) {
            s.fail("E0111", "method '" + display_type(type) + '.' + name + "' is private", span);
        }
        note_import_use(match_home);
        return usable(match);
    }
    // c5 slice 4: an inherent `fn Opt.m` of an enum (an instance's = its template's), in the
    // enum's module; nullptr when there is none (impl methods are impl_method's).
    Function* enum_method(const Type& type, const std::string& name, Span span) {
        auto e = program.enumerations->find(type.name);
        if (e == program.enumerations->end()) {
            return nullptr;
        }
        const auto* named = e->second->instance_of ? e->second->instance_of : e->second;
        const auto qualified_name = named->name + '.' + name;
        const auto* ci = program.check_index ? &program.check_index->Declarations() : nullptr;
        auto check_target = [&](Unit* target) -> Function* {
            std::vector<Function*> qualified;
            Function* direct = nullptr;
            auto visit_fn = [&](Function& f) {
                // An instance also takes its template's impl methods (local only, D479).
                if ((f.conformance_statement && !e->second->instance_of) ||
                    f.name != qualified_name) {
                    return;
                }
                if (e->second->module_name != module.name && !e->second->public_symbol) {
                    s.fail("E0111", "containing type is private to module " + named->module_name,
                           span);
                }
                // A qualified member (IS1 A6) answers `v.m()` like find_method's (D719).
                if (f.conformance_qualifier) {
                    qualified.push_back(&f);
                    return;
                }
                if (&target->module != &module &&
                    (!f.public_symbol || (f.package_only && !same_package(*target, unit)))) {
                    s.fail("E0111", "method '" + qualified_name + "' is private", span);
                }
                if (!direct) {
                    direct = usable(&f);
                }
            };
            if (ci && ci->BodiesReady()) {
                for (Function* f : ci->FunctionsNamed(&target->module, qualified_name)) {
                    visit_fn(*f);
                }
            } else {
                for (auto& f : target->module.functions) {
                    visit_fn(f);
                }
                for (auto& fp : target->module.synthesized_methods) {
                    visit_fn(*fp);
                }
            }
            if (direct) {
                return direct;
            }
            if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
                return f;
            }
            return nullptr;
        };
        if (ci) {
            for (Unit* target : ci->UnitsNamed(named->module_name)) {
                if (auto* f = check_target(target)) {
                    return f;
                }
            }
            return nullptr;
        }
        for (const auto& target : program.units) {
            if (target->module.name != named->module_name) {
                continue;
            }
            if (auto* f = check_target(target.get())) {
                return f;
            }
        }
        return nullptr;
    }
    // IS1 A6 (D719): the qualified members `fn T.I<A>.m` named `T.m` answer `v.m()` when one
    // distinct key is left (poisoned / duplicate-key members skipped); several -> E0416 naming
    // each qualified call. nullptr when there is none.
    Function* qualified_candidate(const std::vector<Function*>& qualified, const Module& owner,
                                  const std::string& type_name, const std::string& name,
                                  Span span) {
        std::vector<Function*> distinct;
        std::set<std::string> keys;
        bool poisoned = false;
        for (auto* f : qualified) {
            if (f->poisoned) {
                poisoned = true;
                continue;
            }
            if (keys.insert(qualified_member_name(*f)).second) {
                distinct.push_back(f);
            }
        }
        if (distinct.size() > 1) {
            std::string options;
            for (const auto* f : distinct) {
                options +=
                    (options.empty() ? "call " : " or ") + qualified_member_name(*f) + "(..)";
            }
            std::string message = "method '" + name + "' of " + type_name;
            message += " is ambiguous between conformances; ";
            message += options;
            s.fail("E0416", message, span);
        }
        if (distinct.empty()) {
            if (poisoned) {
                throw Poisoned{};
            }
            return nullptr;
        }
        if (&owner != &module &&
            (!distinct[0]->public_symbol || foreign_package_only(*distinct[0], owner))) {
            s.fail("E0111", "method '" + type_name + '.' + name + "' is private", span);
        }
        return distinct[0];
    }
    // R5c.1 (D-R5c.10): a sealed std method of a built-in receiver (`type` with references
    // stripped): a view (`Slice` / `SliceMut` methods both answer, the receiver's mutability
    // is checked as an argument), an int / float or StringView. Any loaded std unit counts
    // (D-C292); lookup goes through the signature pass's name index (`program.sealed_methods`).
    Function* sealed_method(const Type& type, const std::string& name) {
        // A sized array receiver (`xs.is_empty()` on `u32[2]`) answers too: it auto-views.
        const bool view = type.form == Type::Array;
        const bool optional = type.form == Type::Optional; // RF1.l: `fn Option.m` on any `T?`
        const bool is_result = type.form == Type::Result;  // L7.5: `fn Result.m` on any `T fails E`
        if (!view && !optional && !is_result &&
            !(type.form == Type::Named &&
              (type.numeric() || type.name == "bool" || type.character() || type.string_view()))) {
            return nullptr;
        }
        const auto found = program.sealed_methods.find(name);
        if (found == program.sealed_methods.end()) {
            return nullptr;
        }
        for (auto* f : found->second) {
            if (view        ? f->method_type->form == Type::Array
                : optional  ? f->method_type->form == Type::Optional
                : is_result ? f->method_type->form == Type::Result
                            : *f->method_type == type) {
                return f;
            }
        }
        return nullptr;
    }
    // D779 / sv-std3: whether the shipped std `module` (one of sealed_method_modules) declares
    // `fn <owner>.<name>` (a bounded owner `fn Slice<T: ops::Eq>.name` too), read from its source
    // on this error path only (the module is not loaded): the editor's open text first (the
    // loader's SourceProvider overlay), else the disk file.
    bool std_module_defines(std::string_view std_module, std::string_view owner,
                            std::string_view name) const {
        std::string text;
        if (const auto open = program.std_overlays.find(std_module);
            open != program.std_overlays.end()) {
            text = open->second;
        } else {
            std::string relative(std_module);
            std::replace(relative.begin(), relative.end(), '.', '/');
            text = shipped_std_text(relative + ".agni");
        }
        std::string head = "fn ";
        head += owner;
        for (auto at = text.find(head); at != std::string::npos; at = text.find(head, at + 1)) {
            auto rest = std::string_view(text).substr(at + head.size());
            if (rest.starts_with('<')) {
                // Skip the owner's generics, nested bounds included (`<T: Foo<U>>`); the '>'
                // of a `->` inside a bound (`<F: Fn(T) -> U>`) closes nothing.
                size_t depth = 0;
                size_t at_close = 0;
                for (; at_close < rest.size(); ++at_close) {
                    if (rest[at_close] == '<') {
                        ++depth;
                    } else if (rest[at_close] == '>' && at_close > 0 && rest[at_close - 1] == '-') {
                        continue;
                    } else if (rest[at_close] == '>' && --depth == 0) {
                        break;
                    }
                }
                rest = at_close < rest.size() ? rest.substr(at_close + 1) : std::string_view{};
            }
            if (rest.starts_with('.') && rest.substr(1).starts_with(name) &&
                (rest.substr(1 + name.size()).starts_with('(') ||
                 rest.substr(1 + name.size()).starts_with('<'))) {
                return true;
            }
        }
        return false;
    }
    // D779: an unknown method on a sealed owner (the StringView lang item, a Slice / SliceMut
    // view). Its std methods are sealed (D778, R5c.1) and answer only once their module is
    // loaded (D-C292): a name the module declares gets the import hint, any other the plain
    // unknown method (a typo).
    [[noreturn]] void sealed_missing_method(const std::string& shown, std::string_view std_module,
                                            std::initializer_list<std::string_view> owners,
                                            const std::string& name, Span span) {
        std::string message = "type '";
        message += shown;
        message += "' has no method '";
        message += name;
        message += '\'';
        const bool loaded = std::ranges::any_of(
            program.units, [&](const auto& unit) { return unit->module.name == std_module; });
        if (!loaded && std::ranges::any_of(owners, [&](std::string_view owner) {
                return std_module_defines(std_module, owner, name);
            })) {
            std::string spelled(std_module);
            for (auto dot = spelled.find('.'); dot != std::string::npos; dot = spelled.find('.')) {
                spelled.replace(dot, 1, "::");
            }
            message += " here; its std methods live in ";
            message += spelled;
            message += ": add `import ";
            message += spelled;
            message += ";`";
        }
        s.fail("E0102", message, span);
    }
    Function* find_method(const Type& receiver_type, const std::string& name, Span span,
                          bool fail_missing = true) {
        bool mutable_view = false; // the innermost reference was `&mut` (a SliceMut receiver)
        const Type* tp = &receiver_type;
        while (tp->reference() || tp->form == Type::Owner) {
            mutable_view = tp->form == Type::MutableReference;
            tp = tp->element.get();
        }
        const Type& type = *tp;
        if (type.form == Type::Parameter) {
            return bound_method(type, name, span, nullptr, fail_missing);
        }
        if (type.form == Type::Named && name == "poll") {
            // R9 step 4: an async fn's operation polls by hand too (an executor, a test).
            if (auto found = program.structures->find(type.name.str());
                found != program.structures->end()) {
                if (found->second->async_fn && found->second->async_fn->async_poll) {
                    return found->second->async_fn->async_poll;
                }
                if (found->second->instance_of && found->second->instance_of->async_fn &&
                    found->second->instance_of->async_fn->async_poll) {
                    return found->second->instance_of->async_fn
                        ->async_poll; // R9 s5 (owner generics)
                }
            }
        }
        const auto* ci = program.check_index ? &program.check_index->Declarations() : nullptr;
        if (auto* f = sealed_method(type, name)) {
            // Precedence (R5c.1): a sealed method answers before a conformance / enum method;
            // std keeps their names apart, so a scalar clash (`u32.eq` sealed + `ops::Eq`) is a
            // std bug reported here instead of a silent shadow.
            if (f->method_type->form == Type::Named) {
                bool clash = false;
                if (ci && ci->BodiesReady()) {
                    clash = ci->HasConformanceMethod(type.name.str(), name);
                } else {
                    for (const auto& [key, value] : program.conformance_methods) {
                        if (std::get<1>(key) == type.name && std::get<3>(key) == name) {
                            clash = true;
                            break;
                        }
                    }
                }
                if (clash) {
                    std::string message = "method '";
                    message += name;
                    message += "' of ";
                    message += type.name;
                    message += " is both a sealed std method and a conformance method";
                    s.fail("E0416", message, span);
                }
            }
            return usable(f);
        }
        auto structure = program.structures->find(type.name);
        if (structure == program.structures->end()) {
            if (auto* f = enum_method(type, name, span)) {
                if (IsStatementMethodTarget(program, type)) {
                    if (auto* imp = impl_method(type, name, span, true); imp && imp != f) {
                        s.fail("E0416",
                               "method '" + name + "' of " + display_type(type) +
                                   " is ambiguous between inherent method and conformance impl",
                               span);
                    }
                }
                return f;
            }
            if (type.form == Type::Optional) {
                if (auto* f = impl_method(type, name, span, true)) {
                    return f;
                }
                if (!fail_missing) {
                    return nullptr;
                }
                // RF1.l: `T?` methods (`ok_or`) live in std::option.
                sealed_missing_method(display_type(type), "std.option", {"Option"}, name, span);
            }
            if (type.form == Type::Result) {
                if (auto* f = impl_method(type, name, span, true)) {
                    return f;
                }
                if (!fail_missing) {
                    return nullptr;
                }
                // L7.5: `T fails E` methods (`map_err`, `or_err`, ...) live in std::result.
                sealed_missing_method(display_type(type), "std.result", {"Result"}, name, span);
            }
            if (IsStatementMethodTarget(program, type)) {
                return impl_method(type, name, span, !fail_missing);
            }
            if (type.form == Type::Array && type.element) {
                if (!fail_missing) {
                    return nullptr;
                }
                // sv-std3 (sv-std2b debt): a view / array receiver's std methods live in
                // std::slice (sealed, R5c.1): the same import hint as StringView's (D779).
                std::string shown = display_type(type);
                if (type.length == Type::unsized) {
                    shown = mutable_view ? "SliceMut<" : "Slice<";
                    shown += display_type(*type.element);
                    shown += '>';
                }
                sealed_missing_method(shown, "std.slice", {"Slice", "SliceMut"}, name, span);
            }
            if (!fail_missing) {
                return nullptr;
            }
            s.fail("E0102", "type '" + display_type(type) + "' has no methods", span);
        }
        if (structure->second->poisoned) {
            throw Poisoned{};
        }
        if (structure->second->module_name != module.name && !structure->second->public_symbol) {
            s.fail("E0111",
                   "containing type is private to module " + structure->second->module_name, span);
        }
        const auto* named =
            structure->second->instance_of ? structure->second->instance_of : structure->second;
        const auto qualified_name = named->name + '.' + name;
        auto check_target = [&](Unit* target) -> Function* {
            // IS1 A6 (D701): qualified members `fn T.I<A>.m` answer `v.m()` only when one
            // is the sole candidate; two -> E0416 naming the qualified call.
            std::vector<Function*> qualified;
            Function* direct = nullptr;
            auto visit_fn = [&](Function& f) {
                if (f.name != qualified_name) {
                    return;
                }
                if (f.conformance_qualifier) {
                    qualified.push_back(&f);
                    return;
                }
                if (&target->module != &module &&
                    (!f.public_symbol || (f.package_only && !same_package(*target, unit)))) {
                    s.fail("E0111", "method '" + qualified_name + "' is private", span);
                }
                if (!direct) {
                    direct = usable(&f);
                }
            };
            if (ci && ci->BodiesReady()) {
                for (Function* f : ci->FunctionsNamed(&target->module, qualified_name)) {
                    visit_fn(*f);
                }
            } else {
                for (auto& f : target->module.functions) {
                    visit_fn(f);
                }
                for (auto& fp : target->module.synthesized_methods) {
                    visit_fn(*fp);
                }
            }
            if (direct) {
                return direct;
            }
            if (auto* f = qualified_candidate(qualified, target->module, named->name, name, span)) {
                return f;
            }
            for (const auto& f : structure->second->fields) {
                if (f.name != name) {
                    continue;
                }
                auto is_callable_field = [&](Type ft) {
                    while (ft.reference() || ft.form == Type::Owner) {
                        if (ft.interface_reference() && ft.element->fn_interface()) {
                            return true;
                        }
                        if (!ft.element) {
                            break;
                        }
                        ft = *ft.element;
                    }
                    if (ft.fn_pointer() || ft.owned_closure() || fn_bounded(ft) != nullptr) {
                        return true;
                    }
                    if (ft.form == Type::Named) {
                        if (const auto st = program.structures->find(ft.name.str());
                            st != program.structures->end() && st->second->closure) {
                            return true;
                        }
                    }
                    return false;
                };
                if (callable_field_probe && is_callable_field(f.type)) {
                    *callable_field_probe = &f; // D-CI3-2: the caller calls through it
                    return nullptr;
                }
                std::string message = "field '" + name + "' is not callable: its type is " +
                                      display_type(f.type) + ", not a function pointer";
                if (f.type.form == Type::Optional && f.type.element &&
                    f.type.element->fn_pointer()) {
                    message += "; an optional fn pointer may be null: unwrap it first (`if let "
                               "g = v." +
                               name + " { g(..) }`)";
                }
                s.fail("E0102", message, span);
            }
            return nullptr;
        };
        if (ci) {
            for (Unit* target : ci->UnitsNamed(structure->second->module_name)) {
                if (auto* f = check_target(target)) {
                    return f;
                }
            }
        } else {
            for (const auto& target : program.units) {
                if (target->module.name != structure->second->module_name) {
                    continue;
                }
                if (auto* f = check_target(target.get())) {
                    return f;
                }
            }
        }
        // An impl of an interface for this type in the interface's or defining module (R4c c2,
        // L-DX.8). Search both the instance's table and (for generic instances) the template's.
        const std::array<const std::map<std::string, std::pair<Function*, const Module*>>*, 2>
            tables{structure->second->interface_methods.get(),
                   named != structure->second ? named->interface_methods.get() : nullptr};
        std::optional<std::pair<Function*, const Module*>> match;
        for (const auto* table : tables) {
            if (!table) {
                continue;
            }
            if (auto found = table->find(name); found != table->end()) {
                match = found->second;
                break;
            }
        }
        if (type.string_view() && !match) {
            if (!fail_missing) {
                return nullptr;
            }
            sealed_missing_method("StringView", "std.string", {"StringView"}, name, span);
        }
        if (type.c_string() && !match) {
            if (!fail_missing) {
                return nullptr;
            }
            // SA.5: CStr / WStr methods all live in their (always loaded) leaf: no hint.
            std::string message = "type '";
            message += display_type(type);
            message += "' has no method '";
            message += name;
            message += '\'';
            s.fail("E0102", message, span);
        }
        if (!match) {
            // is1-a7 (debt :893): two qualified statement members (`Mul<f32>.mul`,
            // `Mul<u8>.mul`) drop the plain alias -> E0416 naming each qualified call.
            std::vector<Function*> qualified;
            std::pair<Function*, const Module*> last_qualified{nullptr, nullptr};
            for (const auto* table : tables) {
                if (!table) {
                    continue;
                }
                for (const auto& entry : *table) {
                    if (entry.second.first && entry.second.first->conformance_qualifier &&
                        entry.first.ends_with('.' + name)) {
                        qualified.push_back(entry.second.first);
                        last_qualified = entry.second;
                    }
                }
            }
            if (qualified.size() > 1) {
                // Fails E0416 for two distinct keys; else the one left. Entries may come from
                // different modules: the privacy + import checks below use the chosen entry's
                // own home (is1-a7 review), so the inner check is skipped (owner = module).
                auto* only =
                    qualified_candidate(qualified, module, structure->second->name, name, span);
                if (only) {
                    for (const auto* table : tables) {
                        if (!table) {
                            continue;
                        }
                        auto hit = std::ranges::find_if(
                            *table, [&](const auto& m) { return m.second.first == only; });
                        if (hit != table->end()) {
                            match = hit->second;
                            break;
                        }
                    }
                }
            } else if (qualified.size() == 1) {
                match = last_qualified;
            }
            if (!match) {
                return nullptr;
            }
        }
        {
            auto [f, home] = *match;
            if (home != &module && (!f->public_symbol || foreign_package_only(*f, *home))) {
                s.fail("E0111", "method '" + structure->second->name + '.' + name + "' is private",
                       span);
            }
            // The caller imports the impl's module, so its deep interface hash (cache key)
            // covers the impl (D569). L-DX.8: an impl in the receiver type's defining module is
            // reached via receiver-driven lookup without importing that module.
            bool imported = home == &module || home->name == named->module_name ||
                            home->name == structure->second->module_name;
            for (const auto& [alias, index] : unit.imports) {
                imported = imported || &program.units[index]->module == home;
            }
            if (!imported) {
                s.fail("E0102",
                       "method '" + structure->second->name + '.' + name +
                           "' comes from an impl in module " + home->name + "; import " +
                           home->name + " to call it",
                       span);
            }
            note_import_use(home);
            return usable(f);
        }
    }
    // H3.2a (history.md#layout-control "Packed", spec section 15 rule 2): a reference promises its
    // type's alignment, which a packed field place may not have.
    uint64_t natural_alignment(const Type& type) {
        std::set<std::string> open;
        const auto laid = layout_type(type, open);
        return laid ? layout_types.alignment(*laid) : 1;
    }
    // H3.3a (history.md#layout-control "Bitfields", L18): a constant written to a
    // `@layout::bits(W)` field must fit W bits (run-time values: P0004 in lowering).
    void bit_constant(uint64_t width, const Type& field, const Expr& value) {
        if (width == 0 || !value.constant || !field.integer() ||
            width >= static_cast<uint64_t>(field.bits())) {
            return;
        }
        const bool is_signed = field.signed_int();
        const Wide low = is_signed ? -(Wide{1} << (width - 1)) : Wide{0};
        const Wide high = is_signed ? (Wide{1} << (width - 1)) - 1 : (Wide{1} << width) - 1;
        if (*value.constant < low || *value.constant > high) {
            s.fail("E0842",
                   "constant " + WideDecimal(*value.constant) + " does not fit bitfield " +
                       field.name + " bits(" + std::to_string(width) + ") (range " +
                       WideDecimal(low) + " to " + WideDecimal(high) + ")",
                   value.span);
        }
    }
    // H3.3a (L19): a bitfield shares its storage unit's bytes, so it has no address.
    void refuse_bitfield_borrow(const Expr& place, const std::string& what) {
        if (place.bit_width != 0) {
            s.fail("E0833",
                   "cannot take " + what + " of bitfield '" + place.text +
                       "': it has no address of its own; copy the field out (`let v = s." +
                       place.text + ";`)",
                   place.span);
        }
    }
    void refuse_packed_borrow(const Expr& place, const std::string& what) {
        refuse_bitfield_borrow(place, what);
        if (place.packed_align == 0) {
            return;
        }
        const std::string name =
            place.kind == Expr::Member ? "field '" + place.text + "'" : "place";
        s.fail("E0833",
               "cannot borrow packed " + name + " for " + what + ": its type needs alignment " +
                   std::to_string(natural_alignment(place.type)) + ", the packed place has " +
                   std::to_string(place.packed_align) +
                   "; copy the field out (`let v = s.f;`) or use `&raw`",
               place.span);
    }
    void receiver(E& e, const Type& expected) {
        if (expected.form == Type::Owner) {
            coerce(e, expected);
            return;
        }
        if (is_owned_interface_type(e->type) && expected.interface_reference() &&
            *e->type.element == *expected.element) {
            if (expected.form == Type::MutableReference && e->is_place && !e->mutable_place &&
                !mutable_index(*e)) {
                s.fail("E0104", "exclusive receiver borrow requires a mutable place", e->span);
            }
            if (!e->is_place) {
                auto temporary = make_expr();
                temporary->kind = Expr::Temporary;
                temporary->span = e->span;
                temporary->type = e->type;
                temporary->symbol = symbols_.FreshId(temporary->span);
                temporary->is_place = temporary->mutable_place = true;
                temporary->args.push_back(std::move(e));
                e = std::move(temporary);
            }
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->autoref = true;
            borrow->text = expected.form == Type::MutableReference ? "&mut" : "&";
            borrow->span = e->span;
            borrow->type = Type::compose(expected.form, e->type);
            borrow->args.push_back(std::move(e));
            e = std::move(borrow);
            coerce(e, expected);
            return;
        }
        if (e->type.form == Type::Owner) {
            dereference(e);
        }
        if (!expected.reference()) {
            raw_value_check(*e);
            dereference(e);
            coerce(e, expected);
            return;
        }
        if (e->type == expected) {
            return;
        }
        if (e->type.reference()) {
            if (expected.form == Type::MutableReference && e->type.form != Type::MutableReference) {
                s.fail("E0102", "a shared receiver cannot provide exclusive access", e->span);
            }
            dereference(e);
        }
        // R5c.1: a sized array receiver of a sealed view method auto-views (`xs.reverse()` is
        // `(&mut xs).reverse()`): borrow the array, then coerce the borrow to the view.
        const auto& want = *expected.element;
        const bool auto_view = want.form == Type::Array && want.length == Type::unsized &&
                               e->type.form == Type::Array && e->type.length != Type::unsized &&
                               *e->type.element == *want.element;
        if (e->type != want && !auto_view) {
            s.fail("E0102", "receiver type does not match its method", e->span);
        }
        if (!e->is_place) {
            auto temporary = make_expr();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = symbols_.FreshId(temporary->span);
            temporary->is_place = temporary->mutable_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
        if (expected.form == Type::MutableReference && !e->mutable_place && !mutable_index(*e)) {
            s.fail("E0104", "exclusive receiver borrow requires a mutable place", e->span);
        }
        refuse_packed_borrow(*e, "the method receiver");
        auto borrow = make_expr();
        borrow->kind = Expr::Borrow;
        borrow->autoref = true;
        borrow->type = auto_view ? Type::compose(expected.form, e->type) : expected;
        borrow->span = e->span;
        borrow->text = expected.form == Type::MutableReference ? "&mut" : "&";
        borrow->args.push_back(std::move(e));
        e = std::move(borrow);
        if (auto_view) {
            expression(e, expected);
        }
    }
    // SA.6 slice 3 (D-C296): an `@runtime::builtin` fn has no body and no symbol; the compiler
    // binds only a direct call (memory_intrinsic). A fn value or any other reference is refused.
    void refuse_builtin_reference(const Function& f, Span span) {
        if (f.builtin) {
            s.fail("E0102",
                   "'" + f.name +
                       "' is a compiler-provided operation (@runtime::builtin): call it "
                       "directly, it cannot be used as a function value",
                   span);
        }
    }
    // R4d d2 (spec 11 Function pointers): a non-local name that names a function (not a
    // constant) in a value position, else nullptr. Leaves every other name to lookup().
    Function* named_function_value(const std::string& name, Span span) {
        if (scopes.HasLocalRoot(name)) {
            return nullptr;
        }
        if (name.find('.') == std::string::npos) {
            if (!functions.contains(name)) {
                const auto* symbol = FindImportedSymbol(unit, name);
                if (!symbol || symbol->kind != Unit::ImportedSymbol::Function) {
                    return nullptr;
                }
            }
            return find_function(name, span);
        }
        if (functions.contains(name)) {
            return find_function(name, span); // `Type.method` of this module
        }
        auto [target, member] = qualified(name, span);
        if (FindConstant(*target, member) || member.find('.') != std::string::npos) {
            return nullptr;
        }
        for (const auto& f : target->functions) {
            if (f.name == member) {
                return find_function(name, span);
            }
        }
        return nullptr;
    }
    // D-C369 (H6.1b): a generic fn named with explicit type args (`f<u32>`, `Box<u8>.cb`) as
    // a value: the args bind as for a call with no arguments (generic_call records the
    // instance and its link name; bounds, arity and inference errors are the call's), and the
    // pointer type is the substituted signature.
    Type generic_function_value(E& e, const Function& f) {
        generic_call(e, f, std::nullopt, false);
        Bindings bound;
        if (e->instance_call) {
            for (const auto& argument : e->instance_call->args) {
                bound.emplace_back(argument);
            }
        }
        bound.resize(f.generics.size());
        return function_pointer_of(f, e->span, &bound);
    }
    // The `fn(..)` pointer type of `f` (E0901 for the forms a pointer cannot carry yet);
    // `bound` = a generic fn's instance args (D-C369).
    Type function_pointer_of(const Function& f, Span span, const Bindings* bound = nullptr) {
        target_feature_use(f, span, "the address of");
        if (!f.generics.empty() && !bound) {
            s.fail("E0901",
                   "a generic function cannot become a function pointer yet; wrap one instance "
                   "in a non-generic fn",
                   span);
        }
        // R6a.7: an `extern C fn` is unsafe to call, but its address is a plain value (calls
        // through any `extern C fn(..)` pointer need `unsafe`, D-C239). A body-form
        // `extern <abi> unsafe fn` (H6.1) is the same: its pointer type is an `extern` one.
        if ((f.unsafe_function && f.c_abi != Function::CAbi::Extern &&
             f.c_abi != Function::CAbi::Local) ||
            f.dyn_interface || f.bound_interface || !f.destructor_target.empty() || f.test ||
            f.bench) {
            s.fail("E0901", "function '" + f.name + "' cannot become a function pointer", span);
        }
        if (std::ranges::find(f.replaces_parameters, true) != f.replaces_parameters.end()) {
            s.fail("E0901",
                   "a function with replaced parameters cannot become a function pointer yet",
                   span);
        }
        // R4-5 (D1025): a container store's callee keeps loans only because every caller places
        // them (store_call); a call through a pointer carries no store plan, so the pointer
        // would store a loan nobody tracks.
        if (f.store_into && std::ranges::any_of(*f.store_into, [](const StoreInto& entry) {
                return entry.whole;
            })) {
            auto diagnostic = diagnostic_rules::error(
                s, diagnostic_rules::pointer_store, span,
                "function '" + f.name +
                    "' may store a borrowed argument into a parameter, which a function "
                    "pointer cannot track yet; call it directly",
                "take-function-pointer",
                "Use a direct call so the checker can track where borrowed arguments are stored.");
            const auto* owner = FindDeclarationOwner(program, f);
            const auto at = diagnostic_rules::signature(f);
            if (owner && owner->source && at.start < at.end &&
                at.end <= owner->source->text.size()) {
                diagnostic.facts->origin.push_back({"contract", owner->source->locate(at),
                                                    "this function may store a borrowed argument"});
            }
            s.fail(std::move(diagnostic));
        }
        Type returned = f.result;
        if (bound) {
            if (f.async_function) {
                std::vector<Type> iargs;
                iargs.reserve(bound->size());
                for (const auto& b : *bound) {
                    iargs.push_back(b.value_or(Type{}));
                }
                returned = InstantiateAsyncOperation(program, unit, s, f, iargs, span);
            } else {
                returned = substitute(f, f.result, *bound);
            }
        } else if (f.async_function) {
            returned = EnsureAsyncOperation(program, unit, s, f);
        }
        if (returned.contains_borrow() || f.borrow_source) {
            s.fail("E0901", "a function pointer returning a borrow is not implemented", span);
        }
        std::vector<Type> params;
        params.reserve(f.parameters.size());
        for (const auto& p : f.parameters) {
            params.push_back(bound ? substitute(f, p.type, *bound) : p.type);
        }
        // R6a.7: a C-convention fn is an `extern C fn(A): R` (a native `fn(A): R` call would
        // use the Agni signature lowering: sret / aggregates differ).
        return Type::function_pointer(std::move(params), returned, f.c_abi != Function::CAbi::None,
                                      f.c_variadic, f.abi);
    }
    // A Fn-family bound erases the closure's 'from' clause. The generic body must
    // hold every possible input until the result dies. Slot zero is the callee,
    // including when an instance will call through a borrowed closure.
    void check_closure_bound_call(E& e, const Type& sig, bool lending = false) {
        for (size_t i = 0; i < sig.params->size(); ++i) {
            expression(e->args[i + 1], (*sig.params)[i]);
        }
        e->type = *sig.element;
        e->link_name = std::string(closure_bound_call);
        e->dyn_slot = Expr::fn_pointer_slot;
        // Even a void call can store one input into another. Do not infer
        // store_result here: a concrete closure could return a reference into
        // the destination itself, not just the loans carried by its value.
        e->store_into = BuildStorePlan(program, *current_function, &sig);
        if (!e->type.contains_borrow()) {
            return;
        }
        e->moves_opaque_inputs =
            e->type.borrow_parameter() && !e->type.copyable() && !sig.params->empty() &&
            std::all_of(e->args.begin() + 1, e->args.end(), [&](const auto& arg) {
                return arg->kind == Expr::Move && arg->type == e->type;
            });
        bool exclusive = false;
        std::vector<size_t> more;
        if (lending && !e->args.empty() && e->args[0]->type.contains_borrow()) {
            exclusive = e->args[0]->type.contains_mutable_borrow();
            e->borrow_source = 0;
        }
        for (size_t i = 0; i < sig.params->size(); ++i) {
            if ((*sig.params)[i].contains_borrow()) {
                exclusive = exclusive || (*sig.params)[i].contains_mutable_borrow();
                if (e->borrow_source) {
                    more.push_back(i + 1);
                } else {
                    e->borrow_source = i + 1;
                }
            }
        }
        if (!more.empty()) {
            e->borrow_sources_more = std::make_shared<const std::vector<size_t>>(std::move(more));
        }
        if (!e->borrow_source && !static_text_result(e->type)) {
            diagnostic_rules::fail(
                s, diagnostic_rules::borrow_missing_input, e->span,
                "a returned borrow requires a borrowed input", "call",
                "Return an owned value or borrow from an input that lives long enough.");
        }
        if (e->type.contains_mutable_borrow() && !exclusive) {
            std::string place;
            Span contract_span{};
            if (e->borrow_source && *e->borrow_source < e->args.size() &&
                e->args[*e->borrow_source]) {
                const auto& bs_arg = *e->args[*e->borrow_source];
                if (bs_arg.kind == Expr::Name) {
                    place = bs_arg.text;
                }
                contract_span = bs_arg.span;
            }
            diagnostic_rules::fail(
                s, diagnostic_rules::borrow_exclusive_input, e->span,
                "a mutable returned borrow requires an exclusive input", "call",
                "Return a shared view for read-only access or borrow from an exclusive input.",
                std::move(place),
                {{"contract", contract_span, "the result borrows from this input"}});
        }
    }
    // R4d d2: `f(x)` through a local fn pointer, `(e)(x)` / `a[i](x)` (parser: text "", args[0]
    // = the callee). False for every other call. `callee_checked`: args[0] is checked already
    // (CI.3: the Member a `v.f(x)` call through a fn-pointer field made).
    bool fn_pointer_call(E& e, bool callee_checked = false) {
        if (e->kind != Expr::Call) {
            return false;
        }
        if (!e->text.empty()) {
            if (e->text.find('.') != std::string::npos || !scopes.HasLocalRoot(e->text)) {
                return false;
            }
            auto callee = make_expr();
            callee->kind = Expr::Name;
            callee->text = e->text;
            callee->span = {e->span.start, e->span.start + e->text.size()};
            e->args.insert(e->args.begin(), std::move(callee));
            e->text.clear();
        }
        if (!callee_checked) {
            expression(e->args[0]);
        }
        // L1442: `h(x)` on `h: &own Fn(..)` / `&mut own FnMut(..)` calls `(*h)(x)`.
        // R4-5 slice 3b (finding 4): `r(x)` on `r: &mut C` / `&C` of a closure type C (an
        // `arena.create(fn ..)` result) calls `(*r)(x)`: the closure-value call below.
        const auto closure_referent = [&](const Type& held) {
            if ((!held.reference() && held.form != Type::Owner) || !held.element ||
                held.element->form != Type::Named || held.element->fn_pointer()) {
                return false;
            }
            const auto found = program.structures->find(held.element->name.str());
            return found != program.structures->end() && found->second->closure;
        };
        const auto unwrap_callable_refs = [&]() {
            for (;;) {
                const Type& held = e->args[0]->type;
                if (!(held.reference() || held.form == Type::Owner) || !held.element) {
                    break;
                }
                if (held.interface_reference() && held.element->fn_interface()) {
                    break;
                }
                if (held.reference() && fn_bounded(*held.element)) {
                    break;
                }
                const Type& elem = *held.element;
                const bool should_deref =
                    elem.fn_pointer() || elem.owned_closure() || closure_referent(held) ||
                    elem.reference() || elem.form == Type::Owner ||
                    (elem.interface_reference() && elem.element && elem.element->fn_interface()) ||
                    fn_bounded(elem) != nullptr;
                if (!should_deref) {
                    break;
                }
                auto dereference = make_expr();
                dereference->kind = Expr::Dereference;
                dereference->span = e->args[0]->span;
                dereference->type = elem;
                dereference->is_place = true;
                dereference->mutable_place =
                    (held.form == Type::MutableReference && !through_shared(*e->args[0])) ||
                    (held.form == Type::Owner && e->args[0]->mutable_place);
                dereference->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(dereference);
            }
        };
        const auto is_callable_now = [&](const Type& p) {
            if (fn_bounded(p) || p.owned_closure() || p.fn_pointer() ||
                (p.interface_reference() && p.element->fn_interface())) {
                return true;
            }
            if (!p.fn_pointer() && p.form == Type::Named) {
                if (const auto f = program.structures->find(p.name.str());
                    f != program.structures->end() && f->second->closure) {
                    return true;
                }
            }
            return false;
        };
        unwrap_callable_refs();
        for (size_t deref_steps = 0;
             !is_callable_now(e->args[0]->type) && deref_steps < max_deref_steps; ++deref_steps) {
            if (!try_deref_step(e->args[0], e->span)) {
                break;
            }
            unwrap_callable_refs();
        }
        const Type pointer = e->args[0]->type;
        // R4d d3 slice 2 (D747): `f(a)` on `f: F` with `F: Fn(A): R` passes `&f` (`&mut f`
        // for FnMut) as the callee; each instance turns it into a direct call of the closure
        // type's fn (or a call through a `fn(A): R` argument), see Instantiator::clone.
        if (const auto* bound = fn_bounded(pointer)) {
            if (e->args[0]->kind != Expr::Name && !e->args[0]->is_place) {
                s.fail("E0901",
                       "calling a closure parameter needs its name (`f(x)`); bind it first",
                       e->args[0]->span);
            }
            const auto& sig = *bound->fn_signature;
            if (e->args[0]->kind != Expr::Name) {
                // d4 slice 4 (D756): a captured `f` (`$env.f` / `*$env.f` inside a closure):
                // wrap the checked place as the Name path's Borrow / Move comes out.
                auto view = make_expr();
                view->span = e->args[0]->span;
                if (bound->fn_bound_once) {
                    view->kind = Expr::Move;
                    view->text = "move";
                    view->type = pointer;
                    record_partial_move(*e->args[0]);
                } else {
                    view->kind = Expr::Borrow;
                    view->text = bound->fn_bound_mutable ? "&mut" : "&";
                    if (bound->fn_bound_mutable && !e->args[0]->mutable_place) {
                        s.fail("E0104", "an exclusive borrow requires a mutable place", view->span);
                    }
                    view->type = Type::compose(bound->fn_bound_mutable ? Type::MutableReference
                                                                       : Type::SharedReference,
                                               pointer);
                }
                view->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(view);
            }
            if (!sig.params->empty() &&
                program.is_lang_item(LangItem::Caller, sig.params->back()) &&
                e->args.size() == sig.params->size()) {
                e->args.push_back(make_caller(e->span, sig.params->back()));
            }
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for closure '" + e->args[0]->text + "': expected " +
                           std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            if (e->args[0]->kind == Expr::Name) {
                auto name = make_expr();
                name->kind = Expr::Name;
                name->text = e->args[0]->text;
                name->span = e->args[0]->span;
                auto borrow = make_expr();
                // d4 slice 2 (D752): an FnOnce-bounded `f` is passed by value (`move f`).
                borrow->kind = bound->fn_bound_once ? Expr::Move : Expr::Borrow;
                borrow->text = bound->fn_bound_once      ? "move"
                               : bound->fn_bound_mutable ? "&mut"
                                                         : "&";
                borrow->span = e->args[0]->span;
                borrow->args.push_back(std::move(name));
                e->args[0] = std::move(borrow);
                expression(e->args[0]);
            }
            check_closure_bound_call(e, sig, bound->fn_bound_lending);
            return true;
        }
        // R4d d3: calling a closure value calls its fn with `&v` (Fn) / `&mut v` (FnMut).
        if (auto found = program.structures->find(pointer.name.str());
            !pointer.fn_pointer() && pointer.form == Type::Named &&
            found != program.structures->end() && found->second->closure) {
            auto borrow = make_expr();
            // d4 (D751): an FnOnce closure is passed by value: the call consumes it.
            borrow->kind = found->second->closure_once ? Expr::Move : Expr::Borrow;
            borrow->text = found->second->closure_once      ? "move"
                           : found->second->closure_mutable ? "&mut"
                                                            : "&";
            borrow->span = e->args[0]->span;
            borrow->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(borrow);
            e->text = found->second->closure->name;
            // d3 slice 7 (D755): a generic closure fn takes the env instance's args explicitly
            // (a parameter used by no capture or param could not be inferred).
            if (found->second->instance_of && !found->second->closure->generics.empty()) {
                auto args = std::make_shared<TypeArguments>();
                for (const auto& a : found->second->instance_args) {
                    args->push_back(
                        {a.form == Type::Parameter ? Type{a.name.str()} : a, nullptr, e->span});
                }
                e->type_args = std::move(args);
                e->type_args_on_type = false;
            }
            return false;
        }
        // R4d d3 slice 3 (D748): `f(a)` on `f: &F` / `&mut F` (F Fn-bounded) passes `f` itself
        // as the env reference (FnMut needs `&mut F`); instances lower it like the by-value
        // bound call (Instantiator::closure_call).
        if (const auto* bound =
                pointer.reference() && pointer.element ? fn_bounded(*pointer.element) : nullptr) {
            if (bound->fn_bound_once) {
                s.fail("E0423",
                       "closure '" + display(*pointer.element) +
                           "' is FnOnce: a call consumes it, so call it by value (`f: " +
                           display(*pointer.element) + "`), not through a reference",
                       e->args[0]->span);
            }
            if (bound->fn_bound_mutable && pointer.form != Type::MutableReference) {
                s.fail("E0423",
                       "closure '" + display(*pointer.element) +
                           "' is FnMut: call it through `&mut " + display(*pointer.element) + "`",
                       e->args[0]->span);
            }
            if (pointer.form == Type::MutableReference && e->args[0]->kind != Expr::Name &&
                e->args[0]->is_place) {
                // d4 slice 4 (D756): a captured `f: &mut F` (`$env.f`) reborrows as
                // `&mut *$env.f`, so the env keeps it for the next call.
                auto dereference = make_expr();
                dereference->kind = Expr::Dereference;
                dereference->span = e->args[0]->span;
                dereference->type = *pointer.element;
                dereference->is_place = true;
                dereference->mutable_place = true;
                dereference->args.push_back(std::move(e->args[0]));
                auto borrow = make_expr();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = dereference->span;
                borrow->type = pointer;
                borrow->args.push_back(std::move(dereference));
                e->args[0] = std::move(borrow);
            }
            const auto& sig = *bound->fn_signature;
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for closure call: expected " +
                           std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            check_closure_bound_call(e, sig, bound->fn_bound_lending);
            return true;
        }
        // R4d d4 slice 3 (D753): `f(a)` on `f: own Fn(..)` / `own FnMut(..)` calls through a
        // borrowed view of the fat owner (`&f` / `&mut f` cast to `&Fn` / `&mut FnMut`, same
        // {env, vtable}); `own FnOnce(..)` passes `move f` and the call frees the env after.
        if (pointer.owned_closure()) {
            const Type& sig = *pointer.element;
            if (!e->args[0]->is_place) {
                s.fail("E0901",
                       "calling an `own " + display(sig) +
                           "` needs a place (`f(x)`); bind it "
                           "first",
                       e->args[0]->span);
            }
            // The callee place is checked already: wrap it as the checker's own Borrow / Move
            // nodes would come out (a closure's `$env.f` capture included).
            auto view = make_expr();
            view->span = e->args[0]->span;
            if (sig.fn_interface_once()) {
                view->kind = Expr::Move;
                view->text = "move";
                view->type = pointer;
                record_partial_move(*e->args[0]);
            } else {
                view->kind = Expr::Borrow;
                view->text = sig.fn_interface_mutable() ? "&mut" : "&";
                if (sig.fn_interface_mutable() && !e->args[0]->mutable_place) {
                    s.fail("E0104", "an exclusive borrow requires a mutable place", view->span);
                }
                view->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                      : Type::SharedReference,
                                           pointer);
            }
            view->args.push_back(std::move(e->args[0]));
            if (!sig.fn_interface_once()) {
                auto cast = make_expr();
                cast->kind = Expr::Cast;
                cast->type = Type::compose(sig.fn_interface_mutable() ? Type::MutableReference
                                                                      : Type::SharedReference,
                                           sig);
                cast->cast_type = cast->type;
                cast->span = view->span;
                cast->args.push_back(std::move(view));
                view = std::move(cast);
            }
            e->args[0] = std::move(view);
            if (!sig.params->empty() &&
                program.is_lang_item(LangItem::Caller, sig.params->back()) &&
                e->args.size() == sig.params->size()) {
                e->args.push_back(make_caller(e->span, sig.params->back()));
            }
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for a call through " + display(pointer) +
                           ": expected " + std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name.clear();
            e->dyn_interface = nullptr;
            e->dyn_slot = 0;
            return true;
        }
        // R4d d3 slice 3 (D748): `f(a)` on `f: &Fn(A): R` / `&mut FnMut(A): R` calls vtable
        // slot 0 with the env pointer (Backend::dynamic_call, like a d1 `&I` method).
        if (pointer.interface_reference() && pointer.element->fn_interface()) {
            const Type& sig = *pointer.element;
            if ((sig.fn_interface_mutable() || sig.fn_interface_once()) &&
                pointer.form != Type::MutableReference) {
                s.fail("E0423",
                       "a " + display(sig) +
                           (sig.fn_interface_once()
                                ? " closure can be called only once: call it through `&mut "
                                : " closure mutates its captures: call it through `&mut ") +
                           display(sig) + "`",
                       e->args[0]->span);
            }
            if (sig.fn_interface_once() && e->args[0]->is_place && e->args[0]->kind != Expr::Move) {
                auto view = make_expr();
                view->kind = Expr::Move;
                view->text = "move";
                view->type = pointer;
                view->span = e->args[0]->span;
                record_partial_move(*e->args[0]);
                view->args.push_back(std::move(e->args[0]));
                e->args[0] = std::move(view);
            }
            if (!sig.params->empty() &&
                program.is_lang_item(LangItem::Caller, sig.params->back()) &&
                e->args.size() == sig.params->size()) {
                e->args.push_back(make_caller(e->span, sig.params->back()));
            }
            if (e->args.size() - 1 != sig.params->size()) {
                s.fail("E0102",
                       "wrong argument count for a call through " + display(pointer) +
                           ": expected " + std::to_string(sig.params->size()) + ", found " +
                           std::to_string(e->args.size() - 1),
                       e->span);
            }
            for (size_t i = 0; i < sig.params->size(); ++i) {
                expression(e->args[i + 1], (*sig.params)[i]);
            }
            e->type = *sig.element;
            e->link_name.clear();
            e->dyn_interface = nullptr;
            e->dyn_slot = 0;
            return true;
        }
        if (!pointer.fn_pointer()) {
            s.fail("E0102",
                   e->args[0]->kind == Expr::Name
                       ? "binding '" + e->args[0]->text + "' is not callable"
                       : "a value of type " + display(pointer) +
                             " is not callable (only fn pointers are)",
                   e->args[0]->span);
        }
        if (e->type_args) {
            s.fail("E0102", "a call through a function pointer takes no type arguments", e->span);
        }
        if (pointer.c_fn_pointer() && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "a call through C function pointer " + display(pointer) +
                    " requires an `unsafe { }` block (the caller upholds its contract)",
                e->span);
        }
        const auto& params = *pointer.params;
        const bool variadic = pointer.c_variadic();
        if (!variadic && !params.empty() && program.is_lang_item(LangItem::Caller, params.back()) &&
            e->args.size() == params.size()) {
            e->args.push_back(make_caller(e->span, params.back()));
        }
        if (variadic ? e->args.size() - 1 < params.size() : e->args.size() - 1 != params.size()) {
            s.fail("E0102",
                   "wrong argument count for a call through " + display(pointer) + ": expected " +
                       (variadic ? "at least " : "") + std::to_string(params.size()) + ", found " +
                       std::to_string(e->args.size() - 1),
                   e->span);
        }
        for (size_t i = 0; i < params.size(); ++i) {
            expression(e->args[i + 1], params[i]);
        }
        for (size_t i = params.size() + 1; i < e->args.size(); ++i) {
            variadic_argument(e->args[i]); // H9.1a (D-C78)
        }
        e->type = *pointer.element;
        e->link_name.clear();
        e->dyn_slot = Expr::fn_pointer_slot;
        return true;
    }
    // H9.1a (spec 14 C variadic imports, D-C66): an argument in a `...` slot must already have a
    // C default-promoted type; Agni never promotes implicitly (E0870 names the explicit fix).
    void variadic_argument(E& arg) {
        if (arg->kind == Expr::Null) {
            s.fail("E0870",
                   "untyped `null` cannot be a C variadic argument (its type is unknown); pass a "
                   "typed null such as `let none: void*? = null;`",
                   arg->span);
        }
        const bool literal = arg->kind == Expr::Integer && arg->literal == Expr::Literal::Number;
        if (literal) {
            // An integer literal types to `c_int` there; a larger one needs its C type.
            expression(arg, Type{"u64"});
            if (arg->constant && *arg->constant > maximum(Type{"i32"})) {
                s.fail("E0870",
                       "integer literal does not fit `c_int` in a C variadic slot; give it a C "
                       "type first: `let v: c_longlong = " +
                           arg->text + ";` (or the C type the format expects)",
                       arg->span);
            }
            arg->type = Type{"i32"};
            return;
        }
        expression(arg);
        const Type& t = arg->type;
        std::string fix;
        if (t.form == Type::Named && t.name == "f32") {
            fix = "`as f64` (C promotes float to double)";
        } else if (t.form == Type::Named && (t.name == "bool" || t.character())) {
            fix = "`as c_int`";
        } else if (t.form == Type::Named && t.integer() && t.bits() < 32) {
            fix = "`as c_int` (C promotes 8 / 16-bit integers to int)";
        } else if ((t.form == Type::Named &&
                    ((t.integer() && t.bits() <= 64) || t.name == "f64")) ||
                   t.pointer() || t.c_fn_pointer() || t.null_niche()) {
            // c_int / c_uint and every wider C integer, double, raw / nullable pointers,
            // `extern C fn` pointers: these cross `...` as written.
            return;
        } else if (const auto* d = DistinctStructure(program, t)) {
            fix = d->c_enum ? "`.repr() as c_int` (a c enum crosses as its representation)"
                            : "`.repr()` (a distinct crosses as its representation)";
        } else if (t.string_view() || t.c_string() || t.slice() || t.reference()) {
            fix = "a raw pointer (`.c_str()` / `.ptr()` / `&raw x`; no automatic pointer)";
        } else {
            fix = "a C scalar or raw pointer (aggregates and Agni-only types do not cross `...`)";
        }
        s.fail("E0870",
               "argument of type '" + display(t) + "' cannot be passed to a C variadic; use " + fix,
               arg->span);
    }
    Binding lookup(const std::string& name, Span span) {
        refuse_capture(name, span);
        if (name.find('.') != std::string::npos) {
            auto dot = name.find('.');
            auto root = name.substr(0, dot);
            for (auto scope = scopes.ReverseBegin(); scope != scopes.ReverseEnd(); ++scope) {
                auto found = scope->find(root);
                if (found == scope->end()) {
                    continue;
                }
                auto b = found->second;
                while (dot != std::string::npos) {
                    auto begin = dot + 1;
                    dot = name.find('.', begin);
                    while (b.type.reference() || b.type.form == Type::Owner) {
                        b.type = *b.type.element;
                    }
                    auto f = field(b.type, name.substr(begin, dot - begin), span).first;
                    if (const auto info = FindDeprecation(f->annotations)) {
                        std::string label = f->name;
                        if (auto st = program.structures->find(b.type.name);
                            st != program.structures->end() && !st->second->tuple) {
                            const auto& base =
                                st->second->instance_of ? *st->second->instance_of : *st->second;
                            label = base.name + "." + f->name;
                        }
                        EmitDeprecationWarning(program, unit, s, span, label, *info, f);
                    }
                    b.type = f->type;
                    b.constant.reset();
                    b.floating_constant.reset();
                }
                return b;
            }
            auto [target, member] = qualified(name, span);
            if (const Constant* found = FindConstant(*target, member)) {
                const Constant& c = *found;
                if (target != &module && !c.public_symbol) {
                    s.fail(diagnostic_rules::with_subject(
                        s, "E0111", "constant '" + name + "' is private to module " + target->name,
                        span, PrivateDeclaration{target->name, c.name, c.span}));
                }
                RequireVisibleMember(program, unit, *target, member, name, span);
                if (c.poisoned) {
                    throw Poisoned{};
                }
                WarnConstantDeprecated(program, unit, s, FindUnitByModule(program, target->name), c, span);
                Binding b{c.type,     c.symbol, false, c.expr->constant, c.expr->floating_constant,
                          c.link_name};
                b.view = static_view_literal(c) ? &c : nullptr;
                b.composite = composite_constant(c) ? &c : nullptr;
                return b;
            }
            for (const auto& g : target->globals) {
                if (!g.is_static || g.name != member) {
                    continue;
                }
                // H4.3: another module's static (`m::TICKS`).
                if (target != &module && !g.public_symbol) {
                    s.fail("E0111", "static '" + name + "' is private to module " + target->name,
                           span);
                }
                RequireVisibleMember(program, unit, *target, member, name, span);
                if (g.poisoned) {
                    throw Poisoned{};
                }
                WarnGlobalDeprecated(program, unit, s, g, span);
                return {g.type, -1, false, {}, {}, g.link_name};
            }
            ProbeName(program, unit, scopes, symbols_, name);
            s.fail(MissingName(s, diagnostic_rules::unknown_constant, name, span,
                                "unknown constant '" + name + "'", "resolve-constant"));
        }
        for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
            if (i->contains(name)) {
                const auto& found_binding = i->at(name);
                if (found_binding.poisoned) {
                    throw Poisoned{};
                }
                if (const auto* global = symbols_.GlobalFor(found_binding.id)) {
                    WarnGlobalDeprecated(program, unit, s, *global, span);
                } else if (const auto* constant = symbols_.ConstantFor(found_binding.id)) {
                    WarnConstantDeprecated(program, unit, s, &unit, *constant, span);
                }
                return found_binding;
            }
        }
        if (const auto* symbol = FindImportedSymbol(unit, name);
            symbol && symbol->kind == Unit::ImportedSymbol::Constant) {
            const auto& constants = program.units[symbol->unit]->module.constants;
            for (const auto& constant : constants) {
                if (constant.name == symbol->name) {
                    if (constant.poisoned) {
                        throw Poisoned{};
                    }
                    WarnConstantDeprecated(program, unit, s, program.units[symbol->unit].get(), constant, span);
                    Binding b{constant.type,
                              constant.symbol,
                              false,
                              constant.expr->constant,
                              constant.expr->floating_constant,
                              constant.link_name};
                    b.view = static_view_literal(constant) ? &constant : nullptr;
                    b.composite = composite_constant(constant) ? &constant : nullptr;
                    return b;
                }
            }
        }
        ProbeName(program, unit, scopes, symbols_, name);
        s.fail(MissingName(s, diagnostic_rules::unknown_binding, name, span,
                            "unknown binding '" + name + "'", "resolve-binding"));
    }
    // R4d d2: a name (or the root of `a.b`) inside a closure literal that names an enclosing
    // param / local and is not bound in the closure's own scopes. Checked before any module
    // constant / fn / import lookup, so a same-named module item cannot silently stand in for
    // the capture.
    void refuse_capture(const std::string& name, Span span) {
        if (current_function && current_function->closure) {
            const auto root = name.substr(0, name.find('.'));
            if (std::ranges::find(current_function->closure_outer, root) ==
                current_function->closure_outer.end()) {
                return;
            }
            for (size_t i = scope_floor; i < scopes.Size(); ++i) {
                if (scopes[i].contains(root)) {
                    return;
                }
            }
            s.fail("E0901",
                   "closure captures '" + root +
                       "' where captures are not supported yet (a capturing closure inside a "
                       "closure or a generic fn); pass it as a parameter",
                   span);
        }
    }
    // RF2.d.7 (Veyl): a non-capturing literal generic over the enclosing fn's parameters (the
    // parser gave it them, D755).
    bool parametric_closure(const Function& f) const {
        return f.closure && !f.generics.empty() && current_function &&
               !current_function->generics.empty();
    }
    // R4d d3: `$closure<N>` when it names a closure literal of this module that captures.
    Function* capturing_closure(const std::string& name, Span span) {
        if (!name.starts_with("$closure") || !functions.contains(name)) {
            return nullptr;
        }
        if (active_body_ctx && active_body_ctx->speculative) {
            DeferNonInstanceTask();
        }
        auto* f = find_function(name, span);
        if (!f || !f->closure) {
            return nullptr;
        }
        if (!f->closure_scanned) {
            std::vector<std::string> rebound;
            f->closure_scanned = true; // before the scan: a nested literal never loops back
            ScanClosure(*f, rebound,
                         [&](const std::string& inner) { return capturing_closure(inner, span); });
            for (const auto& c : f->closure_captures) {
                if (std::ranges::find(rebound, c.name) != rebound.end()) {
                    s.fail("E0901",
                           "closure rebinds captured name '" + c.name +
                               "' in its body; rename the inner binding",
                           f->span);
                }
            }
        }
        return f->closure_captures.empty() ? nullptr : f;
    }
    void infer_closure(Function& f, ExpectedType output, bool force_body = false) {
        if (f.closure && active_body_ctx && active_body_ctx->speculative) {
            DeferNonInstanceTask();
        }
        if ((!ClosureNeedsInference(f) && !force_body) ||
            !checked_closures.insert(f.name).second) {
            return;
        }
        // An outer T can occur solely in the expected result, as in
        // `let f: fn(): T? = fn() => null;`. Its pointer still needs substitution.
        if (output && current_function && f.generics.empty() && NeedsSubstitution(*output)) {
            f.generics = current_function->generics;
        }
        const ClosureScope scope(*this);
        if (!f.infer_closure_result) {
            // `{ ... }` block closure with omitted `: R` or omitted parameter types:
            // fill omitted result from immediate context if concrete, else default to void.
            if (f.result.form == Type::Named && f.result.name.empty()) {
                f.result = (output && !(output->form == Type::Named && output->name.empty()))
                               ? *output
                               : canonical_type("void");
            }
            if (f.result.contains_borrow()) {
                ValidateClosureBorrowResult(s, f, f.result);
            }
            body(f);
            return;
        }
        // Only an explicit : void permits a value to be ignored. A void target
        // must still check the actual expression type before matching the target.
        if (output && output->name != "void") {
            if (output->contains_borrow()) {
                ValidateClosureBorrowResult(s, f, *output);
            }
            f.result = *output;
            f.body->statements.front()->kind = Stmt::Return;
        } else {
            inferred_return.site = f.body->statements.front().get();
        }
        body(f);
    }
    // R4d d3 (D746): a capturing closure literal = an initializer of its anonymous ref struct
    // `mod.$closure<N>$env` whose fields borrow the captures (`&x`, or `&mut x` when the body
    // mutates x), so the b6 / b7 engine holds the loans to the value's last use. The closure fn
    // gets the hidden first param `$env: &Env` (Fn) / `&mut Env` (FnMut).
    void closure_value(E& e, Function& closure, const std::optional<Type>& expected,
                       ExpectedType output) {
        const ClosureContext ctx = ClosureContextOf(expected ? &*expected : nullptr, output.ptr);
        const bool filled_params = FillClosureContext(s, current_function, closure, ctx, e->span);
        const ExpectedType inferred_out =
            ctx.result ? ExpectedType(&*ctx.result)
                       : (output && !output->signature_leaf() ? output : ExpectedType{});
        record_body_effect(program, SummaryEffect::kClosure);
        // d3 slice 4 (D749): a closure nested in a closure captures the enclosing closure's own
        // params / locals like any local. d3 slice 5 (D750): a name from beyond it is the
        // enclosing closure's own capture (its scan took the inner captures), so the inner env
        // chains through `$env`: the source place is `$env.x` (a by-copy field) or `*$env.x`.
        struct Source {
            Type type;
            bool mut = false;
            bool chained = false, outer_copy = false;
        };
        const auto source_of = [&](const std::string& name) -> Source {
            if (current_function && current_function->closure) {
                bool local = false;
                for (size_t i = scope_floor; i < scopes.Size() && !local; ++i) {
                    local = scopes[i].contains(name);
                }
                const auto& outer = *current_function;
                const auto oc = std::ranges::find_if(outer.closure_captures,
                                                     [&](const auto& c) { return c.name == name; });
                if (!local && oc != outer.closure_captures.end() && !outer.parameters.empty() &&
                    outer.parameters[0].name == "$env") {
                    // An FnOnce closure takes `$env` by value (no element); Fn / FnMut by
                    // reference.
                    const auto& env_type = outer.parameters[0].type;
                    const auto& env = *program.structures->at(
                        (env_type.element ? env_type.element->name : env_type.name).str());
                    const auto field = std::ranges::find_if(
                        env.fields, [&](const auto& f) { return f.name == name; });
                    if (field != env.fields.end()) {
                        if (oc->by_copy) {
                            return {field->type, false, true, true};
                        }
                        return {*field->type.element, field->type.form == Type::MutableReference,
                                true, false};
                    }
                }
                if (!local) {
                    s.fail("E0901",
                           "closure nested in a closure captures '" + name +
                               "' that the enclosing closure does not capture; copy or borrow "
                               "it into a local of the enclosing closure first",
                           e->span);
                }
            }
            const auto& b = lookup(name, e->span);
            return {b.type, b.mut, false, false};
        };
        const auto source_place = [&](const Source& src, const std::string& name) -> E {
            auto field = make_expr();
            field->kind = Expr::Name;
            field->text = src.chained ? "$env." + name : name;
            field->span = e->span;
            if (!src.chained || src.outer_copy) {
                return field;
            }
            auto deref = make_expr();
            deref->kind = Expr::Dereference;
            deref->text = "*";
            deref->span = e->span;
            deref->args.push_back(std::move(field));
            return deref;
        };
        std::vector<Source> sources;
        sources.reserve(closure.closure_captures.size());
        for (const auto& c : closure.closure_captures) {
            sources.push_back(source_of(c.name));
        }
        // d3 slice 7 (D755): in a generic fn the closure fn and its env are generic over the
        // enclosing fn's parameters: the env is a template whose parametric instance (`Env<T>`)
        // types the literal, and each generic instance substitutes both (Instantiator).
        const bool generic_env = current_function && !current_function->generics.empty();
        if (generic_env && closure.generics.empty()) {
            closure.generics = current_function->generics;
        }
        if (expected && expected->fn_pointer()) {
            s.fail("E0423",
                   "a capturing closure cannot become a function pointer " + display(*expected) +
                       " (it borrows '" + closure.closure_captures.front().name +
                       "'); call it directly, or capture nothing",
                   e->span);
        }
        auto made = std::make_unique<Structure>();
        auto& env = *made;
        env.name = closure.name + "$env";
        env.module_name = module.name;
        env.span = closure.span;
        env.ref_struct = true;
        env.closure = &closure;
        env.type = Type{module.name + "." + env.name};
        env.type.traits = std::make_shared<TypeTraits>();
        env.type.traits->borrows = true;
        bool any_borrow = false;
        // d4 slice 4 (D756): `x(..)` on a captured FnMut value (`own FnMut`, an FnMut closure,
        // an FnMut-bounded F) needs `&mut x`: the env holds it exclusively (FnMut env).
        const auto calls_mutably = [&](const Type& held) {
            const Type& t =
                held.form == Type::MutableReference && held.element && !held.interface_reference()
                    ? *held.element
                    : held;
            if (t.owned_closure()) {
                return t.element->fn_interface_mutable();
            }
            if (const auto* bound = fn_bounded(t)) {
                return bound->fn_bound_mutable;
            }
            const auto found = program.structures->find(t.name.str());
            return t.form == Type::Named && found != program.structures->end() &&
                   found->second->closure && found->second->closure_mutable;
        };
        std::vector<bool> inferred_moves(closure.closure_captures.size(), false);
        for (size_t ci = 0; ci < closure.closure_captures.size(); ++ci) {
            auto& c = closure.closure_captures[ci];
            const auto& b = sources[ci];
            const bool mutating_call = c.called && calls_mutably(b.type);
            // An `own FnOnce` capture called in the body is moved out: an owned one makes the
            // closure FnOnce, a borrowed one is inferred moved by L7.8 M1 below.
            const auto* once_bound = fn_bounded(b.type);
            const bool ref_once_capture =
                b.type.interface_reference() && b.type.element->fn_interface_once();
            if (c.called && ((b.type.owned_closure() && b.type.element->fn_interface_once()) ||
                             ref_once_capture || (once_bound && once_bound->fn_bound_once))) {
                c.consumed = true;
            }
            const bool opaque = b.type.borrow_parameter() && !b.type.copyable();
            bool mut_body =
                c.assigned || c.written_through || mutating_call || (c.receiver && b.mut);
            for (const auto& m : c.methods) {
                mut_body = mut_body || (b.mut && mutating_method(b.type, m));
            }
            // L7.8 (M1): a capture moved/consumed in the body is inferred moved; M2: a copyable
            // unmutated capture in an owning closure context (`new fn`) is inferred copied.
            if (!c.moved && c.consumed && (!b.type.reference() || ref_once_capture) &&
                (!b.type.contains_borrow() || opaque || ref_once_capture)) {
                c.moved = true;
                inferred_moves[ci] = true;
            } else if (!c.moved && owning_closure_context && b.type.copyable() &&
                       !b.type.contains_borrow()) {
                if (mut_body) {
                    diagnostic_rules::fail(
                        s, diagnostic_rules::storage_boxed_capture, e->span,
                        "closure mutates '" + c.name +
                            "' in an owning closure, which would only mutate an inferred copy; "
                            "write `new fn [move " +
                            c.name + "](..)` to mutate an explicit copy",
                        "box-closure",
                        "Write `[move " + c.name + "]` if an independent copy should mutate.",
                        c.name,
                        {{"capture", e->span, "mutated copyable capture without `[move]`"}});
                }
                c.moved = true;
                inferred_moves[ci] = true;
            }
            if (c.moved) {
                // d4 (D751): `[move x]`: the env owns x (field type = x's type, initializer
                // `move x`), the body reads / writes `$env.x`; moving it out makes FnOnce.
                // d4 slice 3 (D753): moving an enclosing closure's owned capture made that
                // closure FnOnce (its scan saw this list), so its `$env` is by value and the
                // initializer `move $env.x` is a partial move of it.
                if (b.chained && !b.type.copyable() &&
                    current_function->parameters[0].type.element) {
                    s.fail("E0901",
                           "closure nested in a closure moves '" + c.name +
                               "', which the enclosing closure captures by reference; move it "
                               "into the enclosing closure first with `fn [move " +
                               c.name + "](..)`",
                           e->span);
                }
                bool mut = c.assigned || c.written_through || mutating_call ||
                           (inferred_moves[ci] ? (c.receiver && b.mut) : c.receiver);
                for (const auto& m : c.methods) {
                    mut = mut || ((!inferred_moves[ci] || b.mut) && mutating_method(b.type, m));
                }
                c.by_copy = true;
                if (c.consumed && !b.type.copyable()) {
                    env.closure_once = true;
                }
                env.closure_mutable = env.closure_mutable || mut;
                any_borrow = any_borrow || b.type.contains_borrow();
                Field field;
                field.name = c.name;
                field.type = b.type;
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            // DF.3b slice 5 (D766): a noncopyable `ref F` value (an `Fn..`-bounded parameter)
            // is captured by reference like an owned value (`&f` / `&mut f` env field); its
            // opaque loans sit one carried level below the env's (src/borrow/engine.h, D767).
            if (c.consumed && !b.type.copyable() && (!b.type.contains_borrow() || opaque)) {
                s.fail("E0205",
                       "closure moves captured '" + c.name +
                           "' out of its borrow; capture it by value with `fn [move " + c.name +
                           "](..)`",
                       e->span);
            }
            any_borrow = true;
            if (b.type.form == Type::MutableReference && !b.type.interface_reference()) {
                // d3 slice 4 (D749): a `&mut T` capture (`self: &mut S`) reborrows into the env:
                // `&*x` when the body only reads through it, `&mut *x` (an FnMut env holding the
                // exclusive loan) when it assigns / takes `&mut` / calls a mutating method.
                const auto& pointee = *b.type.element;
                if (c.assigned && !c.written_through) {
                    s.fail("E0901",
                           "closure assigns captured reference '" + c.name +
                               "' itself; rebinding a captured borrow is not supported, "
                               "assign through it ('*" +
                               c.name + " = ..') or pass it as a parameter",
                           e->span);
                }
                bool mut = c.assigned || c.written_through || c.receiver || mutating_call;
                for (const auto& m : c.methods) {
                    mut = mut || mutating_method(pointee, m);
                }
                for (const auto& [callee, index] : c.passed) {
                    mut = mut || passes_mutably(closure, sources, callee, index);
                }
                c.by_copy = true;
                c.reborrow = mut ? 2 : 1;
                env.closure_mutable = env.closure_mutable || mut;
                Field field;
                field.name = c.name;
                field.type = mut ? b.type : Type::compose(Type::SharedReference, pointee);
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            if (b.type.contains_borrow() && !opaque) {
                // d3 slice 3 (D748): a shared borrow (`&T`, `self: &S`, `Slice<T>`,
                // StringView) is copied into the env as-is; its loans become the env's.
                // d3 slice 4 (D749): any copyable borrow-holding value (a shared-only ref
                // struct too) copies the same way.
                if (!b.type.copyable()) {
                    s.fail("E0901",
                           "closure captures '" + c.name + "' of borrowed type " + display(b.type) +
                               ": borrowing a noncopyable ref struct or `&mut` interface "
                               "reference into a closure is not supported; move it in with "
                               "`fn [move " +
                               c.name + "](..)` or pass it as a parameter",
                           e->span);
                } else if (c.assigned) {
                    s.fail("E0901",
                           "closure assigns captured borrow '" + c.name +
                               "'; rebinding a captured borrow is not supported, pass it as a "
                               "parameter",
                           e->span);
                }
                c.by_copy = true;
                Field field;
                field.name = c.name;
                field.type = b.type;
                field.span = e->span;
                env.fields.push_back(std::move(field));
                continue;
            }
            // `(*o).n = v` / `*o = v` on an `own T` write through the binding (the place walk
            // clears `assigned` at a Dereference), so they need the same `&mut` env slot.
            bool mut = c.assigned || c.written_through || (c.receiver && b.mut) ||
                       (mutating_call && b.mut);
            for (const auto& m : c.methods) {
                mut = mut || (b.mut && mutating_method(b.type, m));
            }
            env.closure_mutable = env.closure_mutable || mut;
            Field field;
            field.name = c.name;
            field.type =
                Type::compose(mut ? Type::MutableReference : Type::SharedReference, b.type);
            field.span = e->span;
            env.fields.push_back(std::move(field));
        }
        if (!closure.closure_rewritten) {
            closure.closure_rewritten = true;
            RewriteClosure(closure, env, inferred_out.ptr,
                           [this](const Type& type, const std::string& member_name, Span span) {
                               const auto* member = field(type, member_name, span, false).first;
                               return member ? &member->type : nullptr;
                           });
        }
        // d4 (D751): an env of only owned (moved) captures borrows nothing: an ordinary struct
        // (may outlive the frame, drops its captures once).
        env.ref_struct = any_borrow;
        env.type.traits->borrows = any_borrow;
        settle_fields(env);
        if (env.closure_once) {
            env.type.traits->copyable = false;
        }
        const bool mutable_env = env.closure_mutable;
        const bool once_env = env.closure_once;
        (*program.structures)[env.type.name.str()] = &env;
        program.closure_environments.push_back(std::move(made));
        Type env_type = env.type;
        if (generic_env) {
            env.generics = closure.generics;
            env.generic_unit = &unit;
            std::vector<Type> identity;
            identity.reserve(closure.generics.size());
            for (const auto& g : closure.generics) {
                identity.push_back(g.type);
            }
            env_type = InstantiateType(program, &env, nullptr, std::move(identity), &unit, e->span);
        } else {
            std::set<std::string> active;
            MeasureLayout(program, ActiveWorkerLayouts(), active, env_type, s, e->span);
        }
        const Type param_type =
            once_env ? env_type
                     : Type::compose(mutable_env ? Type::MutableReference : Type::SharedReference,
                                     env_type);
        if (closure.parameters.empty() || closure.parameters[0].name != "$env") {
            Parameter p;
            p.name = "$env";
            p.type = param_type;
            p.span = closure.span;
            p.mutable_binding = false;
            closure.parameters.insert(closure.parameters.begin(), std::move(p));
            // The signature pass resolved the written result against user parameters.
            // Both the body and each direct call now have the environment at slot zero.
            // A contextual result is resolved later by infer_closure, after insertion.
            if (closure.borrow_source) {
                ++*closure.borrow_source;
            }
            if (closure.borrow_sources_more) {
                auto more = std::make_shared<std::vector<size_t>>(*closure.borrow_sources_more);
                for (size_t& index : *more) {
                    ++index;
                }
                closure.borrow_sources_more = std::move(more);
            }
            // A result from an exclusive input also carries any loans stored there.
            // Translate the existing user signature without making the environment
            // a store candidate or changing the plan shared by other instances.
            if (closure.store_into) {
                auto plan = std::make_shared<std::vector<StoreInto>>(*closure.store_into);
                for (auto& entry : *plan) {
                    ++entry.dest;
                    for (auto& from : entry.sources) {
                        ++from.index;
                    }
                }
                closure.store_into = std::move(plan);
            }
        } else {
            closure.parameters[0].type = param_type;
        }
        if (closure.async_function && !closure.result.contains_borrow() &&
            closure.borrow_from.empty()) {
            auto more = std::make_shared<std::vector<size_t>>();
            closure.borrow_source.reset();
            for (size_t i = 0; i < closure.parameters.size(); ++i) {
                if (!closure.parameters[i].type.contains_borrow()) {
                    continue;
                }
                if (!closure.borrow_source) {
                    closure.borrow_source = i;
                } else {
                    more->push_back(i);
                }
            }
            closure.borrow_sources_more = more->empty() ? nullptr : std::move(more);
        }
        if (closure.result.contains_borrow() && !closure.borrow_source &&
            !closure.infer_closure_result) {
            ValidateClosureBorrowResult(s, closure, closure.result);
        }
        if (closure.async_function && !closure.async_op &&
            !(closure.infer_closure_result ||
              (closure.result.form == Type::Named && closure.result.name.empty()))) {
            async_signature(closure);
        }
        infer_closure(closure, inferred_out, filled_params);
        e->kind = Expr::Initializer;
        e->text.clear();
        e->field_names.clear();
        e->args.clear();
        for (size_t i = 0; i < closure.closure_captures.size(); ++i) {
            const auto& c = closure.closure_captures[i];
            auto name = source_place(sources[i], c.name);
            if (c.moved && !sources[i].type.copyable()) {
                auto moved = make_expr();
                moved->kind = Expr::Move;
                moved->text = "move";
                moved->span = e->span;
                moved->inferred_capture = inferred_moves[i];
                moved->args.push_back(std::move(name));
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(moved));
                continue;
            }
            if (c.by_copy && c.reborrow != 0) {
                auto deref = make_expr();
                deref->kind = Expr::Dereference;
                deref->text = "*";
                deref->span = e->span;
                deref->args.push_back(std::move(name));
                auto borrow = make_expr();
                borrow->kind = Expr::Borrow;
                borrow->text = c.reborrow == 2 ? "&mut" : "&";
                borrow->span = e->span;
                borrow->args.push_back(std::move(deref));
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(borrow));
                continue;
            }
            if (c.by_copy) {
                e->field_names.push_back(c.name);
                e->args.push_back(std::move(name));
                continue;
            }
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->text = env_type_field_mutable(env_type, i) ? "&mut" : "&";
            borrow->span = e->span;
            borrow->args.push_back(std::move(name));
            e->field_names.push_back(c.name);
            e->args.push_back(std::move(borrow));
        }
        expression(e, env_type);
        // HX1.4: a borrowing closure literal is never an owning `own Fn..` value (an array
        // literal slot took its env as the fat owner's bits); `new fn [..]` makes one.
        if (expected && expected->owned_closure()) {
            s.fail("E0102",
                   "expected " + display(*expected) +
                       ", found a closure that borrows its captures; note: write `new fn [..] "
                       "(..) { .. }`",
                   e->span);
        }
    }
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
    bool mutating_method(const Type& type, const std::string& name) {
        // The built-in array accessors (`len`, `slice`) read.
        if (type.form == Type::Array && array_method(type, name)) {
            return false;
        }
        if (type.form != Type::Named) {
            return true;
        }
        auto found = program.structures->find(type.name.str());
        if (found == program.structures->end()) {
            return true;
        }
        const auto* named = found->second->instance_of ? found->second->instance_of : found->second;
        for (const auto& target : program.units) {
            if (target->module.name != named->module_name) {
                continue;
            }
            for (const auto& f : target->module.functions) {
                if (f.name == named->name + '.' + name && !f.parameters.empty() &&
                    f.parameters[0].name == "self") {
                    return f.parameters[0].type.form == Type::MutableReference;
                }
            }
            for (const auto& fp : target->module.synthesized_methods) {
                if (fp->name == named->name + '.' + name && !fp->parameters.empty() &&
                    fp->parameters[0].name == "self") {
                    return fp->parameters[0].type.form == Type::MutableReference;
                }
            }
        }
        return true;
    }
    bool env_type_field_mutable(const Type& env, size_t i) {
        return program.structures->at(env.name.str())->fields.at(i).type.form ==
               Type::MutableReference;
    }
    // Lossless widening is implicit: same signedness to wider, or unsigned to a wider signed
    // type (SO.2 D935: `u8` -> `i16`). Narrowing and signed -> unsigned keep `as`.
    static bool widens(const Type& from, const Type& to) {
        return from.integer() && to.integer() && from.bits() < to.bits() &&
               (from.signed_int() == to.signed_int() || to.signed_int());
    }
    static bool index_widens(const Type& from, const Type& to) {
        return to.form == Type::Named && to.name == "usize" && from.form == Type::Named &&
               (from.name == "u8" || from.name == "u16" || from.name == "u32");
    }
    void check_index_operand(E& idx) {
        struct Guard {
            bool& flag;
            bool prev;
            ~Guard() {
                flag = prev;
            }
        } guard{allow_index_widening, allow_index_widening};
        allow_index_widening = true;
        expression(idx, Type{"usize"});
    }
    // This diagnostic precedes payload checking. Inspect literals and existing
    // bindings without invoking expression() or committing another diagnostic.
    bool field_may_match(const Expr& value, const Type& field) const {
        if (value.kind == Expr::Null) {
            return field.form == Type::Optional;
        }
        const Type* target = &field;
        while (target->form == Type::Optional) {
            target = target->element.get();
        }
        const auto& expected = *target;
        const bool negative = value.kind == Expr::Unary && value.text == "-";
        const auto& number = negative ? *value.args[0] : value;
        if (number.kind == Expr::Float ||
            (number.kind == Expr::Integer && number.literal == Expr::Literal::Number &&
             expected.floating())) {
            return expected.floating() &&
                   FloatingLiteralValue(program, number, expected, nullptr).has_value();
        }
        if (number.kind == Expr::Integer) {
            if (negative && number.literal != Expr::Literal::Number) {
                return false;
            }
            switch (number.literal) {
            case Expr::Literal::Number:
                return expected.integer() &&
                       IntegerLiteralValue(number, expected, negative, nullptr).has_value();
            case Expr::Literal::Text:
                return expected.string_view();
            case Expr::Literal::Char:
                return expected.character();
            case Expr::Literal::Byte:
                return expected.name == "u8" || widens(Type{"u8"}, expected);
            default:
                return false;
            }
        }
        if (value.kind == Expr::Boolean) {
            return expected.name == "bool";
        }
        const auto accepts = [&](const Type& actual) {
            return actual == field || actual == expected || widens(actual, expected);
        };
        if (value.kind == Expr::Call && !scopes.HasLocalRoot(value.text)) {
            const auto fn = functions.find(value.text);
            return fn != functions.end() && fn->second->generics.empty() &&
                   accepts(fn->second->result);
        }
        if (value.kind == Expr::Name) {
            for (auto it = scopes.ReverseBegin(); it != scopes.ReverseEnd(); ++it) {
                if (const auto found = it->find(value.text); found != it->end()) {
                    const auto& actual = found->second.type;
                    return actual.copyable() && accepts(actual);
                }
            }
        }
        return false; // a speculative check could change inference or issue another error
    }
    // A qualified constructor has already resolved through its module or alias.
    // Only a contextual .tag can acquire different identities in the two arms.
    bool variant_payload(const Expr& e, const Type& arm, const Enumeration* declared) const {
        if (arm.form != Type::Named) {
            return false;
        }
        const auto found = program.enumerations->find(arm.name);
        if (found == program.enumerations->end()) {
            return false;
        }
        const auto* candidate = found->second;
        if (!e.text.starts_with('.') &&
            (!declared || (declared != candidate && declared != candidate->instance_of))) {
            return false;
        }
        const auto name = e.text.substr(e.text.find_last_of('.') + 1);
        const auto tag = std::ranges::find(candidate->variants, name, &Variant::name);
        if (tag == candidate->variants.end() || tag->inactive ||
            tag->fields.size() != e.field_names.size()) {
            return false;
        }
        std::set<std::string_view> seen;
        for (size_t i = 0; i < e.field_names.size(); ++i) {
            const auto& field = e.field_names[i];
            const auto it = std::ranges::find(tag->fields, field, &Field::name);
            if (!seen.insert(field).second || it == tag->fields.end() ||
                (!it->public_symbol && candidate->module_name != module.name) ||
                !field_may_match(*e.args[i], it->type)) {
                return false;
            }
        }
        return true;
    }
    static bool matches_payload(const Expr& e, const Type& arm) {
        // A bare literal took the default i32 because Result itself is not
        // numeric. Check its actual value, including the sign, for each arm.
        const auto literal = [](const Expr& value) {
            return value.kind == Expr::Integer && value.literal == Expr::Literal::Number;
        };
        if (arm.integer() && e.constant &&
            (literal(e) || (e.kind == Expr::Unary && e.text == "-" && literal(*e.args[0])))) {
            return *e.constant >= minimum(arm) && *e.constant <= maximum(arm);
        }
        return arm.name != "void" && (e.type == arm || widens(e.type, arm));
    }
    static bool cast_fits(const Expr& e, const Type& target) {
        if (e.constant) {
            const auto n = *e.constant;
            if (target.integer()) {
                return n >= minimum(target) && n <= maximum(target);
            }
            if (target.half()) {
                return !std::isinf(integer_to_floating(n, target));
            }
            return target.name != "f32" ||
                   (n < f32_overflow_integer() && n > -f32_overflow_integer());
        }
        if (e.floating_constant) {
            const auto n = *e.floating_constant;
            if (target.integer()) {
                return floating_in_integer_range(n, target);
            }
            return target.name == "f64" || !std::isfinite(n) ||
                   std::abs(n) <= half_max(target).value_or(std::numeric_limits<float>::max());
        }
        return true;
    }
    // The checker can diagnose just an operand, e.g. the x in -x or x+1.
    // Never attach a conversion to that operand in place of the whole RHS.
    bool whole_conversion(Span span) const {
        constexpr std::string_view space = " \t\r\n";
        const std::string_view text = s.text;
        const auto before = text.substr(0, span.start).find_last_not_of(space);
        const auto after = text.find_first_not_of(space, span.end);
        if (before == text.npos || after == text.npos ||
            std::string_view(";,)]}").find(text[after]) == text.npos) {
            return false;
        }
        if (text[before] == '=') {
            return before == 0 ||
                   std::string_view("=!<>+-*/%&|^").find(text[before - 1]) == text.npos;
        }
        return std::string_view("(,[:").find(text[before]) != text.npos ||
               text.substr(0, before + 1).ends_with("return");
    }
    bool return_borrow_input(const Expr& e) const {
        const auto* base = &e;
        while (base->kind == Expr::Member || base->kind == Expr::Index ||
               base->kind == Expr::Dereference) {
            base = base->args.front().get();
        }
        if (!current_function || base->kind != Expr::Name || !base->type.reference()) {
            return false;
        }
        const auto& f = *current_function;
        const auto input = [&](size_t i) {
            return i < f.parameters.size() && f.parameters[i].symbol == base->symbol;
        };
        return (f.borrow_source && input(*f.borrow_source)) ||
               (f.borrow_sources_more && std::ranges::any_of(*f.borrow_sources_more, input));
    }
    [[noreturn]] void reject_mismatch(const E& value, const Type& target, std::string message,
                                      bool constructor = false,
                                      const Enumeration* declared = nullptr) {
        const auto& e = *value;
        const bool direct = &value == cast_site.slot;
        const bool returning = direct && !cast_site.callee;
        const auto span = e.span;
        const bool wrap = target.form == Type::Result;
        auto diagnostic = diagnostic_rules::error(
            s, constructor ? diagnostic_rules::result_constructor : diagnostic_rules::type_mismatch,
            span, std::move(message), wrap ? "construct-result" : "convert",
            wrap ? "Choose ok for a success value or err for a failure value."
                 : "Check the expected type and the value supplied here.");
        if (span.start >= span.end || span.end > s.text.size()) {
            s.fail(std::move(diagnostic));
        }
        auto& reviews = diagnostic.facts->reviews;
        const auto offer = [&](std::string title, const std::string& prefix,
                               const std::string& suffix = {}) {
            const auto hash =
                reviews.empty()
                    ? (program.check_index ? program.check_index->EditHash(s) : sha256_hex(s.text))
                    : reviews.front().original_sha256;
            auto& fix = reviews.emplace_back(std::move(title), s.path, hash);
            if (!prefix.empty()) {
                fix.edits.push_back({{span.start, span.start}, prefix});
            }
            if (!suffix.empty()) {
                fix.edits.push_back({{span.end, span.end}, suffix});
            }
        };
        if (wrap) {
            // A plain return transfers an existing owner. In other contexts
            // wrapping it would still need a separate move decision.
            if (!constructor && e.is_place && !e.type.copyable() &&
                (!returning || !return_move_place(e))) {
                s.fail(std::move(diagnostic));
            }
            const auto accepts = [&](const Type& arm) {
                return constructor ? variant_payload(e, arm, declared) : matches_payload(e, arm);
            };
            // A keyword can touch the original punctuation in return(x),
            // return-1 or return.tag. Keep the new constructor a separate
            // token without changing existing spaces or comments.
            const char previous = span.start == 0 ? ' ' : s.text[span.start - 1];
            const bool separate =
                previous == '_' || std::isalnum(static_cast<unsigned char>(previous));
            if (accepts(*target.element)) {
                offer("Wrap in 'ok(...)'", separate ? " ok(" : "ok(", ")");
            }
            if (accepts(*target.error)) {
                offer("Wrap in 'err(...)'", separate ? " err(" : "err(", ")");
            }
        } else if (e.kind == Expr::Name || e.kind == Expr::Member || e.kind == Expr::Index ||
                   e.kind == Expr::Integer || e.kind == Expr::Float || e.kind == Expr::Boolean ||
                   (e.kind == Expr::Call && !operator_methods.contains(&e)) ||
                   e.kind == Expr::MethodCall || e.kind == Expr::PointerMethod ||
                   e.kind == Expr::Length) {
            if (target.numeric() && e.type.numeric() && whole_conversion(span) &&
                cast_fits(e, target)) {
                offer("Convert to " + target.name + " with 'as'", {}, " as " + target.name);
            } else if (target.reference() && *target.element == e.type && !e.packed_align &&
                       !e.bit_width && foreign_root(e) < 0) {
                const bool temporary =
                    direct && cast_site.callee && !cast_site.callee->result.contains_borrow();
                const bool leaves = cast_site.returned && result.contains_borrow();
                if ((!leaves || return_borrow_input(e)) && (e.is_place || temporary)) {
                    if (target.form == Type::SharedReference) {
                        offer("Borrow with '&'", "&");
                    } else if (e.is_place && e.mutable_place) {
                        offer("Borrow mutably with '&mut'", "&mut ");
                    }
                }
            } else if (e.type.reference() && *e.type.element == target && target.copyable()) {
                offer("Dereference with '*'", "*");
            }
        }
        s.fail(std::move(diagnostic));
    }
    void coerce(E& e, const Type& target) {
        if (e.get() == cast_site.value && e->kind == Expr::Cast && e->type == target &&
            e->args.size() == 1 && e->args[0]->span.end < e->span.end &&
            (e->args[0]->type == target || widens(e->args[0]->type, target))) {
            e->redundant_cast = true;
        }
        if (e->type == target || match_default_self_types(e->type, target)) {
            return;
        }
        if (widens(e->type, target) || (allow_index_widening && index_widens(e->type, target))) {
            auto cast = make_expr();
            cast->kind = Expr::Cast;
            cast->type = target;
            cast->cast_type = target;
            cast->span = e->span;
            cast->constant = e->constant;
            cast->args.push_back(std::move(e));
            e = std::move(cast);
            return;
        }
        // `T*` -> `const T*` widens implicitly (history.md#raw-memory Types, like `&mut` -> `&`);
        // one level only (`T**` stays distinct from `const T**`). Same `ptr` in the IR: a retype.
        if (e->type.form == Type::Pointer && target.form == Type::ConstPointer &&
            *e->type.element == *target.element) {
            e->type = target;
            return;
        }
        if (e->type.form == target.form && e->type.element && target.element &&
            e->type.element->fn_interface() && target.element->fn_interface() &&
            e->type.element->fn_interface_transfer() && !target.element->fn_interface_transfer()) {
            const auto& from = *e->type.element;
            const auto& to = *target.element;
            const auto kind_of = [](const Type& t) {
                return t.name.str().substr(0, t.name.str().find('('));
            };
            if (kind_of(from) == kind_of(to) && from.params && to.params &&
                *from.params == *to.params && *from.element == *to.element) {
                e->type = target;
                return;
            }
        }
        if (target.owned_closure() && e->type.form == Type::Owner && !e->type.owned_closure()) {
            owned_closure_coercion(e, target);
            return;
        }
        if (is_owned_interface_type(target) && !target.owned_closure() && e->type.form == Type::Owner &&
            !is_owned_interface_type(e->type)) {
            owned_interface_coercion(e, target);
            return;
        }
        if (target.owned_closure() && e->type.fn_pointer()) {
            fn_interface_coercion(e, target);
            return;
        }
        // R4d d1: `&T` -> `&I` (spec 11 Object safety); `&mut I` -> `&I` stays a mismatch (a
        // receiver call through it is fine).
        if (target.interface_reference() && e->type.reference() && !e->type.interface_reference() &&
            !e->type.slice()) {
            if (target.element->fn_interface()) {
                fn_interface_coercion(e, target);
                return;
            }
            if (is_owned_interface_type(*e->type.element) && !e->type.element->owned_closure()) {
                if (*e->type.element->element != *target.element) {
                    reject_mismatch(e, target,
                                    "expected " + display(target) + ", found " + display(e->type));
                }
                if (target.form == Type::MutableReference &&
                    e->type.form != Type::MutableReference) {
                    s.fail("E0102",
                           "expected " + display(target) + ", found " + display(e->type) +
                               ": a shared reference cannot give exclusive access",
                           e->span);
                }
                auto cast = make_expr();
                cast->kind = Expr::Cast;
                cast->type = target;
                cast->cast_type = target;
                cast->span = e->span;
                cast->args.push_back(std::move(e));
                e = std::move(cast);
                return;
            }
            interface_coercion(e, target);
            return;
        }
        // D2.4 (L-DX.1): `&mut T` -> `&T` is a shared reborrow `&*e` at known non-generic
        // targets (including `SliceMut<T>` -> `Slice<T>`). The borrow checker then freezes
        // writes through the mutable reference while the shared one lives (`E0202`).
        // `&mut I` -> `&I` stays a mismatch (R4d d1; receiver calls work through `&mut I`).
        if (e->type.form == Type::MutableReference && target.form == Type::SharedReference &&
            *e->type.element == *target.element && !target.interface_reference()) {
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = e->span;
            dereference->type = *e->type.element;
            dereference->is_place = true;
            dereference->mutable_place = true;
            dereference->args.push_back(std::move(e));
            auto borrow = make_expr();
            borrow->kind = Expr::Borrow;
            borrow->text = "&";
            borrow->span = dereference->span;
            borrow->type = target;
            borrow->args.push_back(std::move(dereference));
            e = std::move(borrow);
            return;
        }
        // P1-5: `&String` / `&mut String` -> `StringView`, `&ArrayList<T>` / `&mut ArrayList<T>`
        // -> `Slice<T>`, and `&mut ArrayList<T>` -> `SliceMut<T>` view coercions.
        if (e->type.reference() && e->type.element) {
            const auto coerce_via_method = [&](const char* method) {
                Expr* raw = e.get();
                const bool was_prechecked = raw->prechecked;
                raw->prechecked = true;
                auto call = make_expr();
                call->kind = Expr::MethodCall;
                call->text = method;
                call->span = e->span;
                call->args.push_back(std::move(e));
                expression(call, target);
                raw->prechecked = was_prechecked;
                e = std::move(call);
            };
            if (is_owned_string_type(*e->type.element) && target.string_view()) {
                coerce_via_method("view");
                return;
            }
            if (target.element && target.element->form == Type::Array &&
                target.element->length == Type::unsized && target.element->element) {
                if (const Type* elem = array_list_element(*e->type.element);
                    elem && *elem == *target.element->element) {
                    if (target.form == Type::SharedReference) {
                        coerce_via_method("as_slice");
                        return;
                    }
                    if (target.form == Type::MutableReference &&
                        e->type.form == Type::MutableReference) {
                        coerce_via_method("as_mut_slice");
                        return;
                    }
                }
            }
        }
        std::string advice;
        if (target.numeric() && e->type.numeric()) {
            advice = "; use an explicit checked 'as' conversion";
        } else if (e->type.form == Type::Optional && target.form != Type::Optional) {
            advice = "; access the optional payload with if let or the null-default operator";
        }
        reject_mismatch(e, target,
                        "expected " + display(target) + ", found " + display(e->type) + advice);
    }
    Wide integer(const Expr& e, const Type& t, bool negative = false) {
        return *IntegerLiteralValue(e, t, negative, &s);
    }
    // c7 slice 5 (D738): may `e` be checked before its sibling literal, with no expected type?
    // Yes when it holds no untyped number literal, or when it is (a member of) a call to a
    // generic fn whose result is a projection `T.Output` (its type comes from a conformance,
    // never from literal defaulting; `scale(v, 3.0).x != 6.0`).
    bool checkable_first(const E& e) {
        if (!HasUntypedNumber(e)) {
            return true;
        }
        const Expr* base = e.get();
        while ((base->kind == Expr::Member || base->kind == Expr::Dereference ||
                base->kind == Expr::Borrow || base->kind == Expr::Move) &&
               !base->args.empty()) {
            base = base->args[0].get();
        }
        if (base->kind != Expr::Call || scopes.HasLocalRoot(base->text)) {
            return false;
        }
        const auto* f = find_function(base->text, base->span);
        if (!f || f->generics.empty()) {
            return false;
        }
        if (projection_parts(f->result)) {
            return true;
        }
        // D740: `T.Output` of an operator bound resolves to T; keep its D738 behavior.
        return f->result.form == Type::Parameter &&
               std::ranges::any_of(f->generics, [&](const GenericParam& p) {
                   return p.name == f->result.name &&
                          std::ranges::any_of(p.interfaces, [&](const auto& i) {
                              return OutputIsSelf(program, i.second);
                          });
               });
    }
    double floating(const Expr& e, const Type& target) {
        return *FloatingLiteralValue(program, e, target, &s);
    }
    // H4.2 (history.md#memory-model B, D-H4.3): `Atomic<T>` from std::atomic (an instance), or
    // null.
    const Structure* atomic_structure(const Type& type) const {
        const Type* viewed = &type;
        while (viewed->reference() || viewed->form == Type::Owner) {
            viewed = viewed->element.get();
        }
        if (viewed->form != Type::Named) {
            return nullptr;
        }
        const auto found = program.structures->find(viewed->name.str());
        if (found == program.structures->end()) {
            return nullptr;
        }
        const Structure* atomic = found->second;
        if (!program.is_lang_item(LangItem::Atomic, atomic) || atomic->instance_args.size() != 1) {
            return nullptr;
        }
        return atomic;
    }
    // The result type of an Atomic<T> method (hints), or nothing.
    std::optional<Type> atomic_method_type(const Type& receiver, const std::string& name,
                                           Span span) {
        const Structure* atomic = atomic_structure(receiver);
        bool is_explicit = false;
        const auto* op = atomic ? find_atomic_method(name, is_explicit) : nullptr;
        if (!op) {
            return std::nullopt;
        }
        const Type& value = atomic->instance_args[0];
        if (op->name == "store") {
            return Type{"void"};
        }
        return op->orders == 2 ? ResolveLocalType(program, unit, scopes, Type::result(value, value), span) : value;
    }
    // The type `MemoryOrder` (std::atomic), loaded whenever Atomic<T> / a fence is in use.
    Type memory_order_type(Span span) const {
        if (const auto* order = program.lang_enum(LangItem::MemoryOrder)) {
            return order->type;
        }
        s.fail("E0801", "atomic ordering requires the shipped MemoryOrder declaration", span);
    }
    // E0861: an ordering argument must be a `MemoryOrder` case written at the call
    // (`.acquire`, `MemoryOrder.acquire`) and valid for the operation (`role`).
    std::string atomic_order(E& arg, std::string_view role) {
        expression(arg, memory_order_type(arg->span));
        std::string name;
        if (arg->kind == Expr::Variant && arg->args.empty()) {
            const auto dot = arg->text.find_last_of('.');
            name = dot == std::string::npos ? arg->text : arg->text.substr(dot + 1);
        }
        if (name.empty()) {
            s.fail("E0861",
                   "a memory order must be a constant `MemoryOrder` case written at the call "
                   "(`.acquire`), not a computed value",
                   arg->span);
        }
        const bool release_like = name == "release" || name == "acq_rel";
        const bool acquire_like = name == "acquire" || name == "acq_rel";
        std::string_view why;
        if (role == "load" && release_like) {
            why = "a load cannot release; use .acquire, .relaxed or .seq_cst";
        } else if (role == "store" && acquire_like) {
            why = "a store cannot acquire; use .release, .relaxed or .seq_cst";
        } else if (role == "failure" && release_like) {
            why = "a failed compare_exchange only loads, so its failure order cannot release; "
                  "use .acquire, .relaxed or .seq_cst";
        } else if (role == "fence" && name == "relaxed") {
            why = "a relaxed fence orders nothing; use .acquire, .release, .acq_rel or .seq_cst";
        }
        if (!why.empty()) {
            s.fail("E0861",
                   std::string("invalid memory order .").append(name).append(": ").append(why),
                   arg->span);
        }
        return name;
    }
    // E0860: only lock-free atomics exist (spec 12 Atomics rule 2, history.md#memory-model B
    // table). The type check runs where an `Atomic<T>` instance is made (`AtomicLockFree`), so
    // the operation check only has the operation / T match left.
    void atomic_width(const Type& value, const AtomicOperation& op, Span span) {
        if (value.form == Type::Parameter) {
            return; // a generic body: each instance is checked at its own calls
        }
        const bool pointer = value.pointer() || value.null_niche(); // H4.2c: `T*?` too
        const bool flag = value.form == Type::Named && value.name.str() == "bool";
        if (!atomic_method_allowed(op, pointer, flag)) {
            s.fail("E0102",
                   std::string(op.name)
                       .append(" needs an integer Atomic<T>; `")
                       .append(display_type(value))
                       .append(pointer ? "` atomics have load / store / swap / compare_exchange "
                                         "only"
                                       : "` atomics have no arithmetic or nand; use fetch_and / "
                                         "fetch_or / fetch_xor"),
                   span);
        }
    }
    // `a.load()`, `a.store_explicit(v, .release)`, ..: rewritten to Expr::PointerMethod
    // `atomic.<op>` (args = `&Atomic<T>` + the values, link_name = the orderings `a[,b]`,
    // cast_type = T); false when `e` is no Atomic<T> method.
    bool atomic_method(E& e) {
        bool is_explicit = false;
        const AtomicOperation* op = find_atomic_method(e->text, is_explicit);
        if (!op) {
            return false;
        }
        const auto receiver_hint = hint(e->args[0]);
        const Structure* atomic = receiver_hint ? atomic_structure(*receiver_hint) : nullptr;
        if (!atomic) {
            return false;
        }
        const Type value = atomic->instance_args[0];
        const size_t want = 1 + op->values + (is_explicit ? op->orders : 0);
        if (e->type_args) {
            s.fail("E0127", std::string(e->text).append(" is not generic; drop the type arguments"),
                   e->span);
        }
        if (e->args.size() != want) {
            s.fail("E0127",
                   std::string(e->text)
                       .append(" takes ")
                       .append(std::to_string(want - 1))
                       .append(want == 2 ? " argument" : " arguments"),
                   e->span);
        }
        atomic_width(value, *op, e->span);
        expression(e->args[0]);
        receiver(e->args[0], Type::compose(Type::SharedReference, atomic->type));
        for (size_t i = 1; i <= op->values; ++i) {
            expression(e->args[i], value);
        }
        std::string orders = "seq_cst";
        if (is_explicit) {
            const std::string_view role = op->name == "load"    ? "load"
                                          : op->name == "store" ? "store"
                                                                : "rmw";
            orders = atomic_order(e->args[1 + op->values], role);
            if (op->orders == 2) {
                orders.append(",").append(atomic_order(e->args[2 + op->values], "failure"));
            }
            e->args.resize(1 + op->values); // constant cases: nothing to evaluate
        } else if (op->orders == 2) {
            orders = "seq_cst,seq_cst";
        }
        e->kind = Expr::PointerMethod;
        e->link_name = orders;
        e->cast_type = value;
        e->is_place = false;
        if (op->name == "store") {
            e->type = Type{"void"};
        } else if (op->orders == 2) {
            e->type = ResolveLocalType(program, unit, scopes, Type::result(value, value), e->span);
        } else {
            e->type = value;
        }
        e->text = std::string("atomic.").append(op->name);
        return true;
    }
    // `atomic::fence(.acquire)` / `atomic::compiler_fence(.seq_cst)`; false for any other call.
    // H4.2b (D867): also the bare `fence(..)` after `import std::atomic::fence;`.
    bool atomic_fence(E& e) {
        if (scopes.HasLocalRoot(e->text)) {
            return false;
        }
        std::string name;
        if (const auto local = functions.find(e->text);
            local != functions.end() && e->text.find('.') == std::string::npos) {
            if (program.builtin_family(*local->second) != BuiltinFamily::Atomic) {
                return false;
            }
            name = local->second->name;
        } else {
            const auto selected = FindModuleMember(program, unit, e->text);
            if (!selected || program.builtin_family(*selected->first, selected->second) !=
                                 BuiltinFamily::Atomic) {
                return false;
            }
            name = selected->second;
        }
        if (e->type_args || e->args.size() != 1) {
            s.fail("E0127", name + " takes one argument: the MemoryOrder", e->span);
        }
        e->link_name = atomic_order(e->args[0], "fence");
        e->args.clear();
        e->kind = Expr::PointerMethod;
        e->text = "atomic." + name;
        e->type = Type{"void"};
        e->is_place = false;
        return true;
    }
    // Built-in array/view methods: `len()` gives usize; `slice(start, end)` gives a view that is
    // mutable when the receiver is a mutable reference (the checker refines this by expectation).
    static std::optional<Type> array_method(const Type& receiver, const std::string& name) {
        auto viewed = receiver;
        while (viewed.reference() || viewed.form == Type::Owner) {
            viewed = *viewed.element;
        }
        auto type = receiver;
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        if (type.form != Type::Array) {
            return {};
        }
        if (name == "len") {
            return Type{"usize"};
        }
        if (name == "slice") {
            return Type::compose(receiver.form == Type::MutableReference ? Type::MutableReference
                                                                         : Type::SharedReference,
                                 Type::array(*type.element, Type::unsized));
        }
        // H2.2c (D573): a view's data pointer (checked where the call is, raw_view callers).
        if (receiver.slice() && (name == "as_ptr" || name == "as_mut_ptr")) {
            return Type::compose(name == "as_ptr" ? Type::ConstPointer : Type::Pointer,
                                 *type.element);
        }
        return {};
    }
    // H2.2a built-in methods on `T*` / `const T*` (history.md#raw-memory Provenance lowering,
    // Unsafe operations row 3; D588 for the `T*?` results).
    enum class PointerOperand : uint8_t { None, Count, Offset, Origin, Address, Value };
    struct PointerMethodInfo {
        bool unsafe;
        bool arithmetic; // needs a sized pointee (GEP element / size_of divisor)
        PointerOperand operand;
    };
    static std::optional<PointerMethodInfo> pointer_method_info(const std::string& name) {
        using O = PointerOperand;
        static const std::map<std::string, PointerMethodInfo, std::less<>> table{
            {"add", {true, true, O::Count}},
            {"sub", {true, true, O::Count}},
            {"offset", {true, true, O::Offset}},
            {"wrapping_add", {false, true, O::Count}},
            {"wrapping_sub", {false, true, O::Count}},
            {"wrapping_offset", {false, true, O::Offset}},
            {"diff", {true, true, O::Origin}},
            {"addr", {false, false, O::None}},
            {"with_addr", {false, false, O::Address}},
            {"expose_provenance", {false, false, O::None}},
            {"cast", {false, false, O::None}},
            {"cast_mut", {false, false, O::None}},
            {"cast_const", {false, false, O::None}},
            // H2.2b access (spec 15 Raw memory rule 3): all unsafe, all need a sized pointee.
            {"read", {true, true, O::None}},
            {"read_unaligned", {true, true, O::None}},
            {"read_volatile", {true, true, O::None}},
            {"write", {true, true, O::Value}},
            {"write_unaligned", {true, true, O::Value}},
            {"write_volatile", {true, true, O::Value}},
            {"drop_in_place", {true, true, O::None}},
        };
        const auto found = table.find(name);
        return found == table.end() ? std::nullopt : std::optional{found->second};
    }
    // The result type of `receiver.name(..)` (receiver a pointer, name in the table); nothing
    // when it depends on a missing or wrong `cast<U>` argument or a wrong cast direction.
    std::optional<Type> pointer_method_type(const Type& receiver, const std::string& name,
                                            const TypeArguments* type_args) {
        if (name == "add" || name == "sub" || name == "offset") {
            return receiver;
        }
        if (name.starts_with("wrapping_") || name == "with_addr") {
            return Type::compose(Type::Optional, receiver);
        }
        if (name == "diff") {
            return Type{"isize"};
        }
        if (name.starts_with("read")) {
            return *receiver.element;
        }
        if (name.starts_with("write") || name == "drop_in_place") {
            return Type{"void"};
        }
        if (name == "addr" || name == "expose_provenance") {
            return Type{"usize"};
        }
        if (name == "cast") {
            if (!type_args || type_args->size() != 1 || (*type_args)[0].value) {
                return {};
            }
            // RF1.k (Rhift F-014): resolve `U*` as a whole, so a `c opaque` U is a pointee
            // (forming `U*` needs no size), not a refused value type (E0607).
            return ResolveLocalType(program, unit, scopes, Type::compose(receiver.form, (*type_args)[0].type),
                                 (*type_args)[0].span);
        }
        if (name == "cast_mut" && receiver.form == Type::ConstPointer) {
            return Type::compose(Type::Pointer, *receiver.element);
        }
        if (name == "cast_const" && receiver.form == Type::Pointer) {
            return Type::compose(Type::ConstPointer, *receiver.element);
        }
        return {};
    }
    void pointer_method(E& e) {
        const auto info = *pointer_method_info(e->text);
        expression(e->args[0]);
        const Type receiver_type = e->args[0]->type;
        if (!receiver_type.pointer()) {
            s.fail("E0102", "'" + e->text + "' is a pointer method", e->span);
        }
        const bool access = e->text.starts_with("read") || e->text.starts_with("write") ||
                            e->text == "drop_in_place";
        if (info.unsafe && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "'p." + e->text + "' requires an `unsafe { }` block (" +
                    (access              ? std::string("p must point to a live, initialized value")
                     : e->text == "diff" ? std::string("both pointers must be in one allocation")
                                         : "the result must stay inside one allocation; wrapping_" +
                                               e->text + " is the safe form") +
                    ")",
                e->span);
        }
        if (access && !e->text.starts_with("read") && receiver_type.form != Type::Pointer) {
            s.fail("E0102",
                   "'" + e->text +
                       "' writes through the pointer; it needs a `T*`, not `const T*` "
                       "(cast_mut() if the memory is mutable)",
                   e->span);
        }
        // H2.2b slice 2 (D663): every sized pointee reads / writes, aggregates and owners too
        // (read = bitwise move out, write = no drop of the old value, A15 / A16); an unsized
        // array pointee never forms (E0102 "unsized arrays exist only behind views").
        if (e->type_args && e->text != "cast") {
            s.fail("E0127", "'" + e->text + "' is not generic; drop the type arguments", e->span);
        }
        const size_t want = info.operand == PointerOperand::None ? 1 : 2;
        if (e->args.size() != want) {
            s.fail("E0127",
                   e->text + (want == 1 ? "() takes no arguments" : "() takes one argument"),
                   e->span);
        }
        const Type& pointee = *receiver_type.element;
        if (const auto opaque = program.structures->find(pointee.name);
            pointee.form == Type::Named && opaque != program.structures->end() &&
            opaque->second->c_opaque && (access || info.arithmetic)) {
            // R6a.7 slice 3: a `c opaque` pointee has no size: no read / write / arithmetic.
            s.fail("E0607",
                   "'" + e->text + "' needs a sized pointee; c opaque type '" +
                       opaque->second->name + "' has no size or value",
                   e->span);
        }
        if (pointer_read_method(e->text) && stores_borrow(pointee)) {
            s.fail("E0102",
                   "'" + e->text + "' copies `" + display_type(pointee) +
                       "` out of raw memory with no lifetime; a pointee holding a borrow cannot "
                       "be read; reborrow the pointee with `&*p` instead",
                   e->span);
        }
        if (info.arithmetic && pointee == Type{"void"}) {
            s.fail("E0102",
                   std::string(access ? "'" + e->text + "' needs a sized pointee to access"
                                      : "pointer arithmetic needs a sized pointee") +
                       "; cast `void*` with cast<u8>() first",
                   e->span);
        }
        switch (info.operand) {
        case PointerOperand::Count:
        case PointerOperand::Address:
            expression(e->args[1], Type{"usize"});
            break;
        case PointerOperand::Offset:
            expression(e->args[1], Type{"isize"});
            break;
        case PointerOperand::Origin:
            expression(e->args[1], Type::compose(Type::ConstPointer, pointee));
            break;
        case PointerOperand::Value:
            expression(e->args[1], pointee);
            break;
        case PointerOperand::None:
            break;
        }
        auto method_type = pointer_method_type(receiver_type, e->text, e->type_args.get());
        if (!method_type) {
            if (e->text == "cast") {
                s.fail(e->type_args && e->type_args->size() == 1 ? "E0102" : "E0127",
                       "cast takes one type argument: p.cast<U>()", e->span);
            }
            s.fail("E0102",
                   e->text == "cast_mut"
                       ? "cast_mut() turns a `const T*` into `T*`; this pointer is already `T*`"
                       : "cast_const() turns a `T*` into `const T*`; this pointer is already const",
                   e->span);
        }
        e->kind = Expr::PointerMethod;
        e->type = *method_type;
        e->type_args.reset();
        e->is_place = false;
    }
    // R6a.7 slice 3: the `c enum` a path prefix names (`Status`, `m::Status`), else null. No
    // failure on a non-type prefix (`local.field`), so Name checking may ask first.
    const Structure* c_enum_named(const std::string& name) {
        if (name.empty() || scopes.HasLocalRoot(name)) {
            return nullptr;
        }
        const Module* target = &module;
        auto member = name;
        if (auto selected = FindModuleMember(program, unit, name)) {
            target = selected->first;
            member = selected->second;
        } else if (name.find('.') != std::string::npos) {
            return nullptr;
        }
        auto found = program.structures->find(target->name + '.' + member);
        if (found == program.structures->end() || !found->second->c_enum) {
            return nullptr;
        }
        return found->second;
    }
    // The constant `E.member` (or `.member` against an expected E) of a c enum, else null.
    std::pair<const Structure*, const Structure::CEnumMember*>
    c_enum_member(const std::string& text, ExpectedType expected) {
        const auto dot = text.find_last_of('.');
        if (dot == std::string::npos) {
            return {};
        }
        const Structure* d = nullptr;
        if (dot == 0) {
            if (expected) {
                if (auto found = program.structures->find(expected->name);
                    found != program.structures->end() && found->second->c_enum) {
                    d = found->second;
                }
            }
        } else {
            d = c_enum_named(text.substr(0, dot));
        }
        if (!d) {
            return {};
        }
        for (const auto& member : d->c_enum_members) {
            if (member.name == text.substr(dot + 1)) {
                return {d, &member};
            }
        }
        return {d, nullptr};
    }
    // The member's value as a checked literal of the representation (sign kept as a unary).
    E c_enum_literal(const Structure::CEnumMember& member, Span span) {
        auto value = make_expr();
        value->kind = Expr::Integer;
        value->span = span;
        const bool negative = member.value.starts_with('-');
        value->text = negative ? member.value.substr(1) : member.value;
        if (!negative) {
            return value;
        }
        auto unary = make_expr();
        unary->kind = Expr::Unary;
        unary->text = "-";
        unary->span = span;
        unary->args.push_back(std::move(value));
        return unary;
    }
    // `E.member` -> the identity "distinct_repr" over its literal (type E), like E.from_raw(v).
    bool c_enum_constant(E& e, ExpectedType expected) {
        const auto [d, member] = c_enum_member(e->text, expected);
        if (!d) {
            return false;
        }
        if (!member) {
            s.fail("E0100",
                   "c enum '" + d->name + "' has no constant '" +
                       e->text.substr(e->text.find_last_of('.') + 1) + "'",
                   e->span);
        }
        if (d->module_name != module.name && !d->public_symbol) {
            s.fail("E0111", "c enum '" + d->name + "' is private", e->span);
        }
        auto literal = c_enum_literal(*member, e->span);
        expression(literal, d->fields[0].type);
        const auto dot = e->text.find_last_of('.');
        if (dot == 0) {
            if (const auto info = FindDeprecation(d->annotations)) {
                EmitDeprecationWarning(program, unit, s, e->span, d->name, *info, d);
            }
        }
        e->type = dot == 0 ? *expected
                           : ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
        e->kind = Expr::PointerMethod;
        e->text = "distinct_repr";
        e->args.clear();
        e->args.push_back(std::move(literal));
        e->is_place = false;
        e->mutable_place = false;
        return true;
    }
    // H3.1c (D-C63): `D.from_repr(t)` -> D and `d.repr()` -> T, the only conversions of a
    // `distinct D: T`. Both become the identity Expr::PointerMethod "distinct_repr" (args =
    // {operand}): D lowers to T, so lowering passes the value through.
    // The type a `D.from_repr(..)` / `d.repr()` call has (hint), else nullopt.
    // R6a.7 slice 3: a `c enum` also spells them `E.from_raw(t)` / `e.raw()` (spec 14); the
    // suffix length of a builder call `D.from_repr` / `D.from_raw`, else 0 (raw = c enum only).
    static size_t from_suffix(std::string_view text, bool& raw) {
        static constexpr std::string_view repr = ".from_repr", from_raw = ".from_raw";
        raw = text.ends_with(from_raw);
        return text.ends_with(repr) ? repr.size() : raw ? from_raw.size() : 0;
    }
    static size_t read_suffix(std::string_view text, bool& raw) {
        static constexpr std::string_view repr = ".repr", read_raw = ".raw";
        raw = text.ends_with(read_raw);
        return text.ends_with(repr) ? repr.size() : raw ? read_raw.size() : 0;
    }
    static bool conversion_fits(const Structure* d, bool raw) {
        return d && (!raw || d->c_enum);
    }
    // `S.b.raw()` / `S.b.repr()`: the call path is a c enum constant plus the read suffix, so
    // the receiver is the constant, not a module alias (a local root is the usual receiver).
    // RF1.j (F-013): a Call `E.v.m` / `q::E.v.m` whose `E.v` is a payload-less variant of a
    // (non-generic) enum or a `c enum` member, and no function has that name.
    bool payloadless_variant_receiver(const Expr& e) {
        if (e.type_args || scopes.HasLocalRoot(e.text) || functions.contains(e.text)) {
            return false;
        }
        const auto last = e.text.find_last_of('.');
        if (last == std::string::npos || last == 0) {
            return false;
        }
        const auto prefix = e.text.substr(0, last);
        const auto tag_dot = prefix.find_last_of('.');
        if (tag_dot == std::string::npos || tag_dot == 0) {
            return false;
        }
        size_t boundary = 0;
        for (size_t i = 0; i < e.module_segments; ++i) {
            boundary = e.text.find('.', boundary + (i == 0 ? 0 : 1));
        }
        if (e.module_segments && tag_dot <= boundary) {
            return false; // `q::v.m`: the variant needs its enum
        }
        if (c_enum_member(prefix, {}).first) {
            return true; // `vk::Bits.B.raw()`, `Bits.B.m()`
        }
        const auto* enumeration = enum_named(prefix.substr(0, tag_dot), e.span);
        if (!enumeration || !enumeration->generics.empty()) {
            return false;
        }
        const auto tag = prefix.substr(tag_dot + 1);
        return std::ranges::any_of(enumeration->variants, [&](const auto& v) {
            return v.name == tag && v.fields.empty() && !v.inactive;
        });
    }
    // Both `q::C.m(..)` and `C.m(..)` after an item import call m on the constant.
    // Explicit arguments can belong to m, but a constant cannot take type arguments.
    bool imported_constant_receiver(const Expr& e) {
        const auto last = e.text.find_last_of('.');
        if (last == std::string::npos || last == 0 || e.type_args_on_type ||
            functions.contains(e.text)) {
            return false;
        }
        const auto receiver = e.text.substr(0, last);
        if (!e.module_segments) {
            const auto item = unit.imported_symbols.find(receiver);
            return item != unit.imported_symbols.end() &&
                   item->second.kind == Unit::ImportedSymbol::Constant && !scopes.HasLocalRoot(e.text) &&
                   !static_bound_param(e.text);
        }
        if (static_cast<size_t>(std::ranges::count(receiver, '.')) != e.module_segments) {
            return false; // The method must follow a dot, not another module separator.
        }
        const auto selected = FindModuleMember(program, unit, receiver);
        return selected && selected->first->constant_index &&
               selected->second.find('.') == std::string::npos &&
               FindConstant(*selected->first, selected->second);
    }
    bool constant_receiver(const std::string& text) {
        bool raw = false;
        const auto suffix = read_suffix(text, raw);
        return suffix && text.size() > suffix && !scopes.HasLocalRoot(text) &&
               c_enum_member(text.substr(0, text.size() - suffix), {}).first;
    }
    std::optional<Type> distinct_conversion_type(const Expr& e) {
        bool raw = false;
        if (const auto from = from_suffix(e.text, raw); e.kind == Expr::Call && !e.type_args &&
                                                        from && !scopes.HasLocalRoot(e.text) &&
                                                        !functions.contains(e.text)) {
            Type d =
                ResolveType(program, unit, Type{e.text.substr(0, e.text.size() - from)}, e.span);
            if (conversion_fits(DistinctStructure(program, d), raw)) {
                return d;
            }
            if (raw && BackedEnumeration(program, d)) {
                return Type::compose(Type::Optional, d);
            }
            return std::nullopt;
        }
        std::optional<Type> receiver;
        if (const auto repr = read_suffix(e.text, raw);
            e.kind == Expr::Call && e.args.empty() && repr &&
            (scopes.HasLocalRoot(e.text) || constant_receiver(e.text) ||
             (raw && payloadless_variant_receiver(e)))) {
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e.text.substr(0, e.text.size() - repr);
            object->module_segments = e.module_segments; // RF1.j `vk::E.V.raw()`
            object->span = e.span;
            receiver = hint_uncached(object);
        } else if (e.kind == Expr::MethodCall && (e.text == "repr" || e.text == "raw") &&
                   e.args.size() == 1) {
            raw = e.text == "raw";
            receiver = hint(e.args[0]);
        }
        if (!receiver) {
            return std::nullopt;
        }
        const Type recv_base = receiver->reference() ? *receiver->element : *receiver;
        if (const auto* d = DistinctStructure(program, recv_base); conversion_fits(d, raw)) {
            return d->fields[0].type;
        }
        if (raw) {
            if (const auto* backed = BackedEnumeration(program, recv_base)) {
                return *backed->repr_type;
            }
        }
        return std::nullopt;
    }
    bool distinct_conversion(E& e) {
        bool raw = false;
        if (const auto from = from_suffix(e->text, raw); e->kind == Expr::Call && !e->type_args &&
                                                         from && !scopes.HasLocalRoot(e->text) &&
                                                         !functions.contains(e->text)) {
            const Type d = ResolveType(program, unit,
                                        Type{e->text.substr(0, e->text.size() - from)}, e->span);
            if (const auto* backed = raw ? BackedEnumeration(program, d) : nullptr) {
                if (backed->module_name != module.name && !backed->public_symbol) {
                    s.fail("E0111", "enum '" + backed->name + "' is private", e->span);
                }
                if (e->args.size() != 1) {
                    s.fail("E0127",
                           e->text + " takes one " + display_type(*backed->repr_type) + " value",
                           e->span);
                }
                expression(e->args[0], *backed->repr_type);
                e->type = Type::compose(Type::Optional, d);
                e->kind = Expr::PointerMethod;
                e->text = "enum_from_raw";
                e->cast_type = d;
                e->is_place = false;
                return true;
            }
            const auto* target = DistinctStructure(program, d);
            if (!conversion_fits(target, raw)) {
                return false;
            }
            if (target->module_name != module.name && !target->public_symbol) {
                s.fail("E0111", "distinct type '" + target->name + "' is private", e->span);
            }
            if (e->args.size() != 1) {
                s.fail("E0127",
                       e->text + " takes one " + display_type(target->fields[0].type) + " value",
                       e->span);
            }
            expression(e->args[0], target->fields[0].type);
            e->type = d;
        } else if (e->kind == Expr::MethodCall && (e->text == "repr" || e->text == "raw") &&
                   !e->args.empty()) {
            const auto receiver = hint(e->args[0]);
            if (!receiver) {
                return false;
            }
            const Type recv_base = receiver->reference() ? *receiver->element : *receiver;
            if (e->text == "raw") {
                if (const auto* backed = BackedEnumeration(program, recv_base)) {
                    if (e->args.size() != 1) {
                        s.fail("E0127", "raw() takes no arguments", e->span);
                    }
                    expression(e->args[0]);
                    dereference(e->args[0]);
                    e->type = *backed->repr_type;
                    e->kind = Expr::PointerMethod;
                    e->text = "distinct_repr";
                    e->is_place = false;
                    return true;
                }
            }
            const auto* target = DistinctStructure(program, recv_base);
            if (!conversion_fits(target, e->text == "raw")) {
                return false;
            }
            if (e->args.size() != 1) {
                s.fail("E0127", e->text + "() takes no arguments", e->span);
            }
            expression(e->args[0]); // a Copy value (the declaration requires a Copy T)
            dereference(e->args[0]);
            e->type = target->fields[0].type;
        } else {
            return false;
        }
        e->kind = Expr::PointerMethod;
        e->text = "distinct_repr";
        e->is_place = false;
        return true;
    }
    // `X.eq(a, b)` may be a backed enum's static eq only when `X` can name a type: a module
    // function (`slice::eq(..)`, member without a dot) is an ordinary call, and resolving its
    // module alias as a type would fail E0100.
    bool static_eq_candidate(const E& e) {
        if (!e->text.ends_with(".eq") || e->text.size() <= 3 || e->type_args ||
            scopes.HasLocalRoot(e->text) || functions.contains(e->text)) {
            return false;
        }
        const auto member = FindModuleMember(program, unit, e->text);
        return !member || member->second.find('.') != std::string::npos;
    }
    bool backed_enum_eq_method(E& e) {
        const Enumeration* backed = nullptr;
        Type enum_type;
        if (e->kind == Expr::MethodCall && e->text == "eq" && !e->args.empty()) {
            const auto receiver = hint(e->args[0]);
            if (!receiver) {
                return false;
            }
            Type base = *receiver;
            while (base.reference()) {
                base = *base.element;
            }
            backed = BackedEnumeration(program, base);
            if (!backed || enum_method(base, "eq", e->span) ||
                impl_method(base, "eq", e->span, true)) {
                return false;
            }
            enum_type = base;
            if (e->args.size() != 2) {
                s.fail("E0127", "eq() takes one &" + display_type(enum_type) + " argument",
                       e->span);
            }
            expression(e->args[0]);
            dereference(e->args[0]);
            coerce(e->args[0], enum_type);
            expression(e->args[1], Type::compose(Type::SharedReference, enum_type));
            if (!e->args[1]->type.reference()) {
                s.fail("E0102", "eq() argument must be &" + display_type(enum_type),
                       e->args[1]->span);
            }
            dereference(e->args[1]);
            coerce(e->args[1], enum_type);
        } else if (e->kind == Expr::Call && static_eq_candidate(e)) {
            const Type d =
                ResolveType(program, unit, Type{e->text.substr(0, e->text.size() - 3)}, e->span);
            backed = BackedEnumeration(program, d);
            if (!backed || enum_method(d, "eq", e->span) || impl_method(d, "eq", e->span, true)) {
                return false;
            }
            enum_type = d;
            if (backed->module_name != module.name && !backed->public_symbol) {
                s.fail("E0111", "enum '" + backed->name + "' is private", e->span);
            }
            if (e->args.size() != 2) {
                s.fail("E0127", e->text + " takes two &" + display_type(enum_type) + " arguments",
                       e->span);
            }
            for (auto& arg : e->args) {
                expression(arg, Type::compose(Type::SharedReference, enum_type));
                if (!arg->type.reference()) {
                    s.fail("E0102", e->text + " expects &" + display_type(enum_type), arg->span);
                }
                dereference(arg);
                coerce(arg, enum_type);
            }
        } else {
            return false;
        }
        for (auto& arg : e->args) {
            auto wrapped = make_expr();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = arg->span;
            wrapped->type = *backed->repr_type;
            wrapped->args.push_back(std::move(arg));
            arg = std::move(wrapped);
        }
        e->kind = Expr::Binary;
        e->text = "==";
        e->type = Type{"bool"};
        e->is_place = false;
        return true;
    }
    // `T.from_be(v)` / `T.from_le(v)` / `T.from_{le,be,ne}_bytes(b)` with T an integer type
    // name: {T, the member}, else nothing.
    std::optional<std::pair<Type, std::string>> int_static(const Expr& e) const {
        if (!simple_type_member_call(e) || e.type_args || scopes.HasLocalRoot(e.text)) {
            return std::nullopt;
        }
        const auto dot = e.text.find('.');
        if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
            return std::nullopt;
        }
        const Type t{e.text.substr(0, dot)};
        std::string member = e.text.substr(dot + 1);
        if (!t.integer() ||
            (member != "from_be" && member != "from_le" && member != "from_le_bytes" &&
             member != "from_be_bytes" && member != "from_ne_bytes")) {
            return std::nullopt;
        }
        return std::pair{t, std::move(member)};
    }
    // A const initializer's `K.op(..)` / `(e).op(..)` with op an integer method: checked as
    // the method (its constant receiver folds); false leaves `e` untouched.
    bool int_constant_call(E& e) {
        const auto dot = e->text.find_last_of('.');
        const IntegerMethod* info = nullptr;
        if (e->kind == Expr::Call && dot != std::string::npos && !e->type_args) {
            info = FindIntegerMethod(std::string_view(e->text).substr(dot + 1));
            if (!info) {
                return false;
            }
            auto object = make_expr();
            object->kind = Expr::Name;
            object->text = e->text.substr(0, dot);
            object->module_segments = e->module_segments;
            object->span = e->span;
            const auto self_hint = hint_uncached(object);
            if (!self_hint || !IsIntegerReceiver(*self_hint)) {
                return false;
            }
            info->RegisterHint(*self_hint);
            invalidate_hint(e.get());
            e->text = e->text.substr(dot + 1);
            e->kind = Expr::MethodCall;
            e->args.insert(e->args.begin(), std::move(object));
        }
        return e->kind == Expr::MethodCall && int_method(e, info);
    }
    // `x.count_ones()` .. on an integer receiver (MethodCall) or `T.from_be(v)` .. (Call);
    // false when `e` is neither.
    // H7.1 (spec 5 SIMD and numeric hardware rule 6, D904): compiler-known bit / byte
    // methods on every integer type. `x.op(..)` and `T.from_*(v)` become Expr::PointerMethod
    // "int.<op>" (args = the integer or byte array [+ the u32 rotate count], cast_type = the
    // integer type T); a constant operand folds here, so constants and run time agree.
    bool int_method(E& e, const IntegerMethod* info = nullptr) {
        Type t;
        std::string op;
        if (auto found = int_static(*e)) {
            t = found->first;
            op = std::move(found->second);
            if (e->args.size() != 1) {
                s.fail("E0127",
                       e->text + " takes one " +
                           display_type(op.ends_with("_bytes") ? IntegerBytesType(t) : t) + " value",
                       e->span);
            }
            expression(e->args[0], op.ends_with("_bytes") ? IntegerBytesType(t) : t);
            if (op == "from_be" || op == "from_le") {
                dereference(e->args[0]);
            }
        } else if (e->kind == Expr::MethodCall && !e->args.empty()) {
            const auto self_hint = hint(e->args[0]);
            if (!self_hint || !IsIntegerReceiver(*self_hint)) {
                return false;
            }
            if (!info) {
                info = FindIntegerMethod(e->text);
                if (!info) {
                    return false;
                }
            }
            info->RegisterHint(*self_hint);
            op = e->text;
            if (e->type_args) {
                s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
            }
            if (e->args.size() != (info->count ? 2u : 1u)) {
                s.fail("E0127",
                       op + (info->count ? " takes one u32 argument" : " takes no arguments"),
                       e->span);
            }
            expression(e->args[0]);
            dereference(e->args[0]);
            t = e->args[0]->type;
            if (info->unsigned_only && t.signed_int()) {
                s.fail("E0102",
                       op + " needs an unsigned integer; `" + display_type(t) +
                           "` is signed (cast to the unsigned type of the same width)",
                       e->span);
            }
            if (info->count) {
                expression(e->args[1], Type{"u32"});
                dereference(e->args[1]);
            }
        } else {
            return false;
        }
        e->kind = Expr::PointerMethod;
        e->type = info ? info->ResultType(t) : t;
        e->cast_type = t;
        e->is_place = false;
        e->text = "int." + op;
        if (e->type.integer() || e->type.name == "bool") {
            const auto& arg = e->args[0];
            const bool counted = e->args.size() == 2;
            if (arg->constant && (!counted || e->args[1]->constant)) {
                if (const auto folded = FoldIntegerMethod(
                        program, s, op, *arg->constant, counted ? *e->args[1]->constant : Wide{0},
                        t, e->span)) {
                    e->constant = *folded;
                }
            } else if (op.ends_with("_bytes") && op.starts_with("from_") &&
                       arg->kind == Expr::ArrayLiteral) {
                if (const auto folded = FoldIntegerBytes(op, *arg, t)) {
                    e->constant = *folded;
                }
            }
        }
        return true;
    }
    // H7.7 (D-H7.10, D920-D923): compiler-known math methods on `f32` / `f64`.
    // `x.op(..)` becomes Expr::PointerMethod "float.<op>" (args = the receiver + its operands,
    // cast_type = the float type). Transcendentals call the correctly-rounded crux_math_*
    // runtime members; the rest are exact IEEE operations. f16 / bf16 have none yet (debt).
    Type float_method_type(Type receiver, const FloatMethod& method, Span span = {}) {
        while (receiver.reference()) {
            receiver = *receiver.element;
        }
        if (method.returns_pair) {
            return program.navigating ? Type::tuple({receiver, receiver})
                                      : MakeTuple(program, &unit, {receiver, receiver}, span);
        }
        return receiver;
    }
    // `x.sqrt()` .. on an f32 / f64 receiver; false when `e` is not one.
    bool float_method(E& e) {
        if (e->kind != Expr::MethodCall || e->args.empty()) {
            return false;
        }
        const auto self_hint = hint(e->args[0]);
        const auto* method = self_hint ? FindFloatMethod(*self_hint, e->text) : nullptr;
        if (!method) {
            return false;
        }
        // Register the inferred pair before argument checking, including on failures.
        if (method->returns_pair) {
            float_method_type(*self_hint, *method);
        }
        const std::string op = e->text;
        using FloatArgs = FloatMethod::Args;
        const FloatArgs args = method->args;
        if (e->type_args) {
            s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
        }
        expression(e->args[0]);
        dereference(e->args[0]);
        const Type t = e->args[0]->type;
        const size_t count = args == FloatArgs::kNone ? 0 : args == FloatArgs::kSameTwo ? 2 : 1;
        const Type operand = args == FloatArgs::kI32 ? Type{"i32"} : t;
        if (e->args.size() != count + 1) {
            s.fail("E0127",
                   op + (count == 0   ? std::string(" takes no arguments")
                         : count == 1 ? " takes one " + display_type(operand) + " argument"
                                      : " takes two " + display_type(operand) + " arguments"),
                   e->span);
        }
        for (size_t i = 1; i <= count; ++i) {
            expression(e->args[i], operand);
            dereference(e->args[i]);
            if (!(e->args[i]->type == operand)) {
                s.fail("E0102",
                       op + " expects " + display_type(operand) + ", found " +
                           display_type(e->args[i]->type),
                       e->args[i]->span);
            }
        }
        // so-0 (h7-7f nit): constant bounds that always panic P0011 (lo > hi or a NaN bound) are
        // E0501, like the other constant forms of a runtime panic.
        if (op == "clamp" && e->args.size() == 3 && e->args[1]->floating_constant &&
            e->args[2]->floating_constant &&
            !(*e->args[1]->floating_constant <= *e->args[2]->floating_constant)) {
            s.fail("E0501",
                   "clamp bounds are constant and always panic P0011: needs lo <= hi, neither NaN",
                   e->span);
        }
        e->kind = Expr::PointerMethod;
        e->type = float_method_type(t, *method, e->span);
        e->cast_type = t;
        e->is_place = false;
        e->text = "float." + op;
        return true;
    }
    // H7.3 (spec SIMD rule 3): a lane-wise binary operator on two values of one Simd type. No
    // `==` / `<` (vectors implement neither Eq nor Order): compares are `lanes_*` methods.
    void simd_binary(E& e, bool logical, bool compare, bool shift) {
        const auto& op = e->text;
        const Type t = e->args[0]->type;
        if (logical || compare) {
            s.fail("E0102",
                   "Simd values have no '" + op +
                       "'; compare lanes with lanes_eq / lanes_ne / lanes_lt / lanes_le / "
                       "lanes_gt / lanes_ge (a lane mask)",
                   e->span);
        }
        // H7.7f (D909 overruled, D928): one operand may be a scalar of the lane type exactly
        // (no implicit conversion); it becomes `simd.splat(x)`, so lowering sees two vectors.
        // A shift count may be a scalar; a shifted scalar may not.
        const Type& right = e->args[1]->type;
        const size_t scalar = !t.simd() ? 0 : !right.simd() ? 1 : 2;
        const Type vector = scalar == 0 ? right : t;
        if (scalar == 2 ? !(right == t)
                        : !vector.simd() || !(e->args[scalar]->type == *vector.element) ||
                              (shift && scalar == 0)) {
            const std::string found =
                "found `" + display_type(t) + "` and `" + display_type(right) + "`";
            if (scalar != 2 && vector.simd() && !(shift && scalar == 0)) {
                s.fail("E0102",
                       "operator '" + op + "' broadcasts a scalar of the lane type `" +
                           display_type(*vector.element) + "` only (no implicit conversion); " +
                           found,
                       e->args[scalar]->span);
            }
            s.fail("E0102",
                   "operator '" + op + "' needs two values of one Simd type" +
                       (shift ? std::string(" or a lane-type scalar shift count")
                              : std::string(" or a Simd and a lane-type scalar")) +
                       "; " + found,
                   e->span);
        }
        if (scalar != 2) {
            auto splat = make_expr();
            splat->kind = Expr::PointerMethod;
            splat->text = "simd.splat";
            splat->span = e->args[scalar]->span;
            splat->type = vector;
            splat->cast_type = vector;
            splat->is_place = false;
            splat->args.push_back(std::move(e->args[scalar]));
            e->args[scalar] = std::move(splat);
        }
        const Type& lane = *vector.element;
        const bool wrapping = op == "+%" || op == "-%" || op == "*%";
        if (lane.floating() ? op != "+" && op != "-" && op != "*" && op != "/"
                            : !(wrapping || shift || op == "+" || op == "-" || op == "*" ||
                                op == "/" || op == "%" || op == "&" || op == "|" || op == "^")) {
            s.fail("E0102",
                   "operator '" + op + "' does not apply to `" + display_type(vector) + "` lanes",
                   e->span);
        }
        e->type = vector;
    }
    // H7.3 (spec 5 SIMD and numeric hardware rules 2-4, history.md#simd Lane semantics):
    // compiler-known methods of `Simd<T, N>`. `v.op(..)` and `X.splat(x)` / `X.from_array(a)` (X a
    // `TxN` alias) become Expr::PointerMethod "simd.<op>" (args = the receiver first, then the
    // arguments; cast_type = the receiver's Simd type). No constant folding: a Simd value is
    // never a constant (lowering builds it per lane, also at O0).
    static Type simd_receiver(Type receiver) {
        while (receiver.reference()) {
            receiver = *receiver.element;
        }
        return receiver;
    }
    // `f32x4.splat(x)` / `f32x4.from_array(a)` / `f32x4.load(xs, i)`: {the Simd type, the
    // member}, else nothing.
    std::optional<std::pair<Type, std::string>> simd_static(const Expr& e) const {
        if (!simple_type_member_call(e) || e.type_args || scopes.HasLocalRoot(e.text)) {
            return std::nullopt;
        }
        const auto dot = e.text.find('.');
        if (dot == std::string::npos || e.text.find('.', dot + 1) != std::string::npos) {
            return std::nullopt;
        }
        const auto root = e.text.substr(0, dot);
        std::string member = e.text.substr(dot + 1);
        if (member != "splat" && member != "from_array" && member != "load") {
            return std::nullopt;
        }
        if (const auto alias = SimdAlias(root); alias && !ShadowsSimd(program, unit, root)) {
            return std::pair{Type::simd_of(canonical_type(alias->first), alias->second),
                             std::move(member)};
        }
        // `type V3 = Simd<f32, 3>;` names a Simd of any lane count (spec SIMD rule 1): the only
        // spelling with static members when N is not a `TxN` name.
        if (const auto named = FindVisibleAlias(program, unit, root);
            named && named->alias.generics.empty() && named->alias.resolved &&
            named->alias.resolved->simd()) {
            return std::pair{*named->alias.resolved, std::move(member)};
        }
        return std::nullopt;
    }
    void simd_arity(const E& e, size_t count, const std::string& what) {
        if (e->args.size() != count + 1) {
            s.fail("E0127", e->text + " takes " + what, e->span);
        }
    }
    void simd_lanes_need(const E& e, const Type& t, bool ok, const std::string& what) {
        if (!ok) {
            s.fail("E0102",
                   e->text + " needs " + what + " lanes; `" + display_type(t) + "` has " +
                       display_type(*t.element) + " lanes",
                   e->span);
        }
    }
    // `v.op(..)` on a Simd receiver (MethodCall) or `X.splat(x)` / `X.from_array(a)` (Call);
    // false when `e` is neither.
    bool simd_method(E& e) {
        Type t;
        std::string op;
        if (auto found = simd_static(*e)) {
            t = found->first;
            op = std::move(found->second);
            if (op == "load") {
                // Bounds-checked unaligned load of lanes xs[i .. i + N] (P0006).
                if (e->args.size() != 2) {
                    s.fail("E0127",
                           e->text + " takes a " + display_type(SimdView(t, false)) +
                               " and a usize index",
                           e->span);
                }
                expression(e->args[0], SimdView(t, false));
                expression(e->args[1], Type{"usize"});
                dereference(e->args[1]);
            } else if (e->args.size() != 1) {
                s.fail("E0127",
                       e->text + " takes one " +
                           display_type(op == "splat" ? *t.element
                                                      : Type::array(*t.element, t.length)) +
                           " value",
                       e->span);
            }
            if (op != "load") {
                expression(e->args[0],
                           op == "splat" ? *t.element : Type::array(*t.element, t.length));
            }
            e->kind = Expr::PointerMethod;
            e->type = t;
            e->cast_type = t;
            e->is_place = false;
            e->text = "simd." + op;
            return true;
        }
        if (e->kind != Expr::MethodCall || e->args.empty()) {
            return false;
        }
        const auto self_hint = hint(e->args[0]);
        const auto* method = self_hint ? FindSimdMethod(*self_hint, e->text) : nullptr;
        if (!method) {
            return false;
        }
        method->RegisterHint(*self_hint);
        op = e->text;
        if (e->type_args) {
            s.fail("E0127", "'" + op + "' is not generic; drop the type arguments", e->span);
        }
        expression(e->args[0]);
        dereference(e->args[0]);
        t = e->args[0]->type;
        const Type& lane = *t.element;
        Type produced = method->ResultType(t);
        const auto same_operands = [&](size_t count) {
            simd_arity(e, count,
                       count == 1 ? "one " + display_type(t) + " argument"
                                  : std::to_string(count) + " " + display_type(t) + " arguments");
            for (size_t i = 1; i <= count; ++i) {
                expression(e->args[i], t);
                dereference(e->args[i]);
            }
        };
        if (op.starts_with("lanes_") || op == "min" || op == "max") {
            same_operands(1);
        } else if (op == "mul_add") {
            simd_lanes_need(e, t, lane.floating(), "float");
            same_operands(2);
        } else if (const int extra = method->lane_math_args; extra >= 0) {
            // H7.8: per-lane crux_math_* (same bits as the scalar method on each lane).
            simd_lanes_need(e, t, lane.floating() && !lane.half(), "f32 or f64");
            if (extra == 0) {
                simd_arity(e, 0, "no arguments");
            } else {
                same_operands(1);
                if (e->args.size() == 2 && !(e->args[1]->type == t)) {
                    s.fail("E0102",
                           op + " expects " + display_type(t) + ", found " +
                               display_type(e->args[1]->type),
                           e->args[1]->span);
                }
            }
        } else if (op == "sqrt" || op == "floor" || op == "ceil" || op == "round" ||
                   op == "trunc") {
            simd_lanes_need(e, t, lane.floating(), "float");
            simd_arity(e, 0, "no arguments");
        } else if (op == "abs") {
            simd_lanes_need(e, t, lane.floating() || lane.signed_int(), "signed integer or float");
            simd_arity(e, 0, "no arguments");
        } else if (op == "reduce_and" || op == "reduce_or" || op == "reduce_xor") {
            simd_lanes_need(e, t, lane.integer(), "integer");
            simd_arity(e, 0, "no arguments");
        } else if (op == "store") {
            // Bounds-checked unaligned store of the lanes to ys[i .. i + N] (P0006).
            simd_arity(e, 2, "a " + display_type(SimdView(t, true)) + " and a usize index");
            expression(e->args[1], SimdView(t, true));
            expression(e->args[2], Type{"usize"});
            dereference(e->args[2]);
        } else if (op.starts_with("reduce_") || op == "to_array") {
            simd_arity(e, 0, "no arguments");
        } else if (op == "any" || op == "all") {
            simd_lanes_need(e, t, lane.integer(), "integer (mask)");
            simd_arity(e, 0, "no arguments");
        } else if (op == "select") {
            // D897 / D908: `mask.select(a, b)` picks a's lane where the mask lane's sign bit is
            // set, else b's; a and b are one Simd type with N lanes of the mask's width.
            simd_lanes_need(e, t, lane.integer(), "integer (mask)");
            simd_arity(e, 2, "two Simd arguments of one type");
            expression(e->args[1]);
            dereference(e->args[1]);
            produced = e->args[1]->type;
            if (!produced.simd() || produced.length != t.length ||
                produced.element->bits() != lane.bits()) {
                s.fail("E0102",
                       "select on a `" + display_type(t) + "` mask needs Simd operands of " +
                           std::to_string(t.length) + " lanes of " + std::to_string(lane.bits()) +
                           " bits, found `" + display_type(produced) + "`",
                       e->args[1]->span);
            }
            expression(e->args[2], produced);
            dereference(e->args[2]);
        } else if (op == "shuffle") {
            simd_shuffle(e, t, produced);
        }
        e->kind = Expr::PointerMethod;
        e->type = produced;
        e->cast_type = t;
        e->is_place = false;
        e->text = "simd." + op;
        return true;
    }
    // `a.shuffle([i0, ..])` / `a.shuffle(b, [i0, ..])` (spec SIMD rule 4): a constant index
    // array of M = 1..64 entries, each < N (one input) or < 2N (lanes of a, then b), else
    // E0852. The two-input form keeps b; the one-input form passes a twice (lowering). The
    // indices land in the array literal's constants; `shuffled` becomes `Simd<T, M>`.
    void simd_shuffle(E& e, const Type& t, Type& shuffled) {
        if (e->args.size() != 2 && e->args.size() != 3) {
            s.fail("E0127", "shuffle takes `[indices]` or `other, [indices]`", e->span);
        }
        const bool pair = e->args.size() == 3;
        if (pair) {
            expression(e->args[1], t);
            dereference(e->args[1]);
        }
        auto& indices = e->args.back();
        if (indices->kind != Expr::ArrayLiteral || indices->args.empty() ||
            indices->args.size() > 64) {
            s.fail("E0852",
                   "shuffle indices must be an array literal of 1 to 64 constant lane numbers",
                   indices->span);
        }
        const uint64_t limit = pair ? 2 * t.length : t.length;
        for (auto& index : indices->args) {
            expression(index, Type{"usize"});
            if (!index->constant || *index->constant < 0 ||
                *index->constant >= static_cast<Wide>(limit)) {
                s.fail("E0852",
                       index->constant
                           ? "shuffle index " +
                                 std::to_string(static_cast<uint64_t>(*index->constant)) +
                                 " is outside lanes 0.." + std::to_string(limit - 1)
                           : std::string("shuffle index must be a constant lane number"),
                       index->span);
            }
        }
        indices->type = Type::array(Type{"usize"}, indices->args.size());
        shuffled = Type::simd_of(*t.element, indices->args.size());
    }
    // H3.1c (D-C63): `a == b` / `a != b` on one distinct D compare the representations (both
    // operands wrapped in "distinct_repr", the T compare lowers as usual); any other operator
    // is refused: D inherits no arithmetic or ordering.
    void distinct_compare(E& e, const Structure& d, const Type& type) {
        // A borrowed operand (`a: &D`, `a == b`) compares its pointee, as operator_call does.
        for (auto& arg : e->args) {
            if (const auto given = hint(arg); given && given->reference()) {
                expression(arg);
                dereference(arg);
                coerce(arg, type);
            } else {
                expression(arg, type);
            }
        }
        const auto& op = e->text;
        // Walk a distinct-of-distinct chain (`distinct Key: Id; distinct Id: u64`) down to the base
        // representation: one "distinct_repr" per link, so the T compare lowers as usual.
        std::vector<Type> chain;
        std::set<std::string> seen{d.name};
        chain.push_back(d.fields[0].type);
        while (const auto* link = DistinctStructure(program, chain.back())) {
            if (!seen.insert(link->name).second) {
                break; // a cycle is the recursive by-value E0102's to report
            }
            chain.push_back(link->fields[0].type);
        }
        const Type& repr = chain.back();
        // R6a.7 slice 3 (spec 14): a c enum also takes `&` / `|` / `^` within itself (flags);
        // the T operation is wrapped back into E below.
        const bool bitwise = d.c_enum && (op == "&" || op == "|" || op == "^");
        if (op != "==" && op != "!=" && !bitwise) {
            s.fail("E0102",
                   "operator '" + op + "' is not defined on distinct type '" + d.name +
                       "' (only == / != come from its representation; use .repr())",
                   e->span);
        }
        if (!repr.numeric() && !repr.character() && !repr.pointer() && repr.name != "bool") {
            s.fail("E0102",
                   "'" + op + "' on distinct type '" + d.name + "' needs it on " +
                       display_type(repr),
                   e->span);
        }
        for (auto& arg : e->args) {
            for (const Type& link : chain) {
                auto wrapped = make_expr();
                wrapped->kind = Expr::PointerMethod;
                wrapped->text = "distinct_repr";
                wrapped->span = arg->span;
                wrapped->type = link;
                wrapped->args.push_back(std::move(arg));
                arg = std::move(wrapped);
            }
        }
        e->type = Type{"bool"};
        if (bitwise) {
            e->type = repr;
            auto wrapped = make_expr();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = e->span;
            wrapped->type = type;
            wrapped->args.push_back(std::move(e));
            e = std::move(wrapped);
        }
    }
    void backed_enum_compare(E& e, const Enumeration& en, const Type& type) {
        for (auto& arg : e->args) {
            if (const auto given = hint(arg); given && given->reference()) {
                expression(arg);
                dereference(arg);
                coerce(arg, type);
            } else {
                expression(arg, type);
            }
        }
        for (auto& arg : e->args) {
            auto wrapped = make_expr();
            wrapped->kind = Expr::PointerMethod;
            wrapped->text = "distinct_repr";
            wrapped->span = arg->span;
            wrapped->type = *en.repr_type;
            wrapped->args.push_back(std::move(arg));
            arg = std::move(wrapped);
        }
        e->type = Type{"bool"};
    }
    // H2.2c (D573, D574, D660): `Slice.from_raw_parts([anchor,] p, len)` /
    // `SliceMut.from_raw_parts_mut([anchor,] p, len)`, unsafe. Rewritten to Expr::PointerMethod
    // (text = the method name, args as written). The view borrows the anchor reference when
    // given, else the pointer's own place (scoped like `&p`), so it never outlives either.
    // DF.3c (D772): `SliceMut.from_raw_parts_split(anchor, p, len)` is the split anchor: the
    // view holds the anchor's own loans (no new reborrow, anchor not moved), so several views
    // cut from one named `&mut` anchor are siblings that never conflict with each other; the
    // caller promises they are disjoint (the unsafe obligation).
    void raw_view(E& e) {
        const bool split = e->text == "SliceMut.from_raw_parts_split";
        const bool mut = split || e->text == "SliceMut.from_raw_parts_mut";
        const std::string spelled = e->text;
        if (split && e->args.size() != 3) {
            s.fail("E0127", "SliceMut.from_raw_parts_split takes (anchor, pointer, length)",
                   e->span);
        }
        if (split && e->args[0]->kind != Expr::Name) {
            s.fail("E0102",
                   "a split anchor must be a named `&mut` reference or view (a local or "
                   "parameter), not an expression",
                   e->args[0]->span);
        }
        if (unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "'" + spelled +
                    "' requires an `unsafe { }` block (p must be non-null, aligned and point "
                    "to len initialized values in one allocation" +
                    (mut ? std::string(", not aliased while the view lives") : "") + ")",
                e->span);
        }
        if (e->args.size() != 2 && e->args.size() != 3) {
            s.fail("E0127", spelled + " takes ([anchor,] pointer, length)", e->span);
        }
        const bool anchored = e->args.size() == 3;
        if (anchored) {
            expression(e->args[0]);
            const auto& anchor = e->args[0]->type;
            if (mut ? anchor.form != Type::MutableReference : !anchor.reference()) {
                s.fail("E0102",
                       spelled + "'s anchor must be " +
                           (mut ? "a `&mut` reference" : "a reference") + " the view borrows from",
                       e->args[0]->span);
            }
        }
        auto& pointer = e->args[anchored ? 1 : 0];
        expression(pointer);
        if (!pointer->type.pointer()) {
            s.fail("E0102", spelled + " takes a raw pointer to the first element", pointer->span);
        }
        if (mut && pointer->type.form != Type::Pointer) {
            s.fail("E0102", spelled + " needs a `T*`, not `const T*`", pointer->span);
        }
        const Type element = *pointer->type.element;
        if (element == Type{"void"}) {
            s.fail("E0102", spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                   pointer->span);
        }
        if (e->type_args) { // RF1.j (F-016): `Slice<T>.from_raw_parts`: T is the element
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                s.fail(code, spelled + " takes one type argument (the element)", e->span);
            }
            const Type written = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            if (written != element) {
                s.fail("E0102",
                       spelled + "<" + display_type(written) + "> needs a pointer to `" +
                           display_type(written) + "`, found `" + display_type(pointer->type) + "`",
                       pointer->span);
            }
            e->type_args = nullptr;
            e->type_args_on_type = false;
        }
        // RF1.j (F-016, D1028): an unanchored view of `p.cast<u8>()` / `p.add(n)` borrows the
        // root pointer place `p`, as if the chain were bound to a local first.
        if (!anchored && !pointer->is_place && !raw_view_pointer_root(*pointer)) {
            diagnostic_rules::fail(
                s, diagnostic_rules::pointer_anchor, pointer->span,
                "a view without an anchor borrows its pointer; bind the pointer to a local "
                "first or pass an anchor",
                "borrow-pointer",
                "The checker needs a stable pointer location. Bind the pointer before "
                "constructing the view and keep its backing storage alive.",
                {}, {{"expression", pointer->span, "this pointer expression has no tracked root"}});
        }
        expression(e->args[anchored ? 2 : 1], Type{"usize"});
        e->kind = Expr::PointerMethod;
        e->text = split ? "from_raw_parts_split" : mut ? "from_raw_parts_mut" : "from_raw_parts";
        e->type = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                Type::array(element, Type::unsized));
        e->is_place = false;
    }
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
                      std::optional<std::unordered_set<std::string_view>>& seen) const {
        if (t.pointer() || t.reference() || t.signature_leaf()) {
            return false;
        }
        if (t.contains_linear()) {
            return true; // DF.4a: a `linear struct` value (or one holding it)
        }
        if (t.form == Type::Parameter) {
            if (const auto* active_params = ActiveTypeParameters(program)) {
                for (const auto& parameter : *active_params) {
                    if (parameter.linear_bound && parameter.type == t) {
                        return true;
                    }
                }
            }
            return false;
        }
        if ((t.element && holds_linear(*t.element, seen)) ||
            (t.error && holds_linear(*t.error, seen))) {
            return true;
        }
        // D589: Uninit<Linear> is not Linear (the obligation returns at assume_init).
        if (t.form != Type::Named || !t.traits || !t.traits->parametric || t.traits->never_drops) {
            return false;
        }
        if (!seen) {
            seen.emplace();
        }
        if (!seen->insert(t.name.str()).second) {
            return false;
        }
        if (auto structure = program.structures->find(t.name);
            structure != program.structures->end()) {
            if (!structure->second->closure && linear_argument(*structure->second, seen)) {
                return true;
            }
            for (const auto& field : structure->second->fields) {
                if (holds_linear(field.type, seen)) {
                    return true;
                }
            }
        }
        if (auto enumeration = program.enumerations->find(t.name);
            enumeration != program.enumerations->end()) {
            if (linear_argument(*enumeration->second, seen)) {
                return true;
            }
            for (const auto& variant : enumeration->second->variants) {
                for (const auto& field : variant.fields) {
                    if (holds_linear(field.type, seen)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    // D666 / D668: one layout walker (laid_out), the IrTypes kept for the folded answers.
    lowering::IrTypes layout_types;
    std::optional<lowering::IrType> layout_type(const Type& t, std::set<std::string>& open) {
        return CheckedIrShape(layout_types, program, t, open);
    }
    // H9.2b (D-C69): E0872 unless `t` is a table type (symbol_table_shape); `call` names
    // the call in the message.
    void link_table_check(const Type& t, Span span, const std::string& call) {
        std::string why;
        if (!symbol_table_shape(program, t, why)) {
            s.fail("E0872", why + " ('" + call + "')", span);
        }
    }
    // L-7 slice 1: E0102 unless `t` is a reflect struct (reflect_descriptor).
    void reflect_check(const Type& t, Span span) {
        std::string why;
        if (!ReflectDescriptor(program, t, why)) {
            s.fail("E0102", why, span);
        }
    }
    void validate_meta_annotation_type(const Type& ann, Span span) {
        if (TypeMentionsParameter(ann)) {
            return;
        }
        const auto found = ann.form == Type::Named ? program.structures->find(ann.name)
                                                   : program.structures->end();
        if (found == program.structures->end() || found->second->meta_annotation_targets == 0) {
            s.fail("E0801", "type " + display_type(ann) + " is not a `@meta::annotation` struct",
                   span);
        }
    }
    static std::string meta_short_type_name(const Program& program, const Type& t) {
        if (t.form == Type::Named) {
            if (const auto st = program.structures->find(t.name); st != program.structures->end()) {
                return st->second->name;
            }
            if (const auto en = program.enumerations->find(t.name);
                en != program.enumerations->end()) {
                return en->second->name;
            }
        }
        return crux::display_type(t);
    }
    void fold_meta_fn_query(E& e, bool has_only, const Function& target_fn, const Type& ann_type) {
        if (!TypeMentionsParameter(ann_type) && user_annotations_checked) {
            const UserAnnotation* hit = nullptr;
            for (const auto& ua : target_fn.user_annotations) {
                if (ua.resolved_struct == ann_type.name.str()) {
                    hit = &ua;
                    break;
                }
            }
            if (has_only) {
                const bool found_ann = hit != nullptr;
                e->kind = Expr::Boolean;
                e->text = found_ann ? "true" : "false";
                e->constant = Wide{found_ann ? 1 : 0};
                e->type = Type{"bool"};
                e->args.clear();
                e->type_args.reset();
                e->is_place = false;
                return;
            }
            const Type opt_type = Type::compose(Type::Optional, ann_type);
            e->args.clear();
            e->type_args.reset();
            e->is_place = false;
            if (hit && hit->evaluated) {
                e->kind = Expr::Present;
                e->type = opt_type;
                e->args.push_back(clone_constant(*hit->evaluated, e->span));
            } else {
                e->kind = Expr::Null;
                e->type = opt_type;
            }
            return;
        }
        e->kind = Expr::PointerMethod;
        e->text = has_only ? "meta_fn_has_annotation" : "meta_fn_annotation";
        e->type = has_only ? Type{"bool"} : Type::compose(Type::Optional, ann_type);
        e->cast_type = ann_type;
        e->link_name = target_fn.link_name;
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
    }
    void fold_meta_type_query(E& e, const std::string& method, const Type& target,
                              const Type* ann_type) {
        if (method == "Type.name") {
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Text;
            e->text = meta_short_type_name(program, target);
            e->type = StringViewType(program, s, e->span);
            e->args.clear();
            e->instance_call.reset();
            e->type_args.reset();
            e->is_place = false;
            return;
        }
        const std::vector<UserAnnotation>* list = nullptr;
        if (target.form == Type::Named) {
            if (const auto st = program.structures->find(target.name);
                st != program.structures->end()) {
                list = &st->second->user_annotations;
            } else if (const auto en = program.enumerations->find(target.name);
                       en != program.enumerations->end()) {
                list = &en->second->user_annotations;
            }
        }
        const UserAnnotation* hit = nullptr;
        if (list && ann_type) {
            for (const auto& ua : *list) {
                if (ua.resolved_struct == ann_type->name.str()) {
                    hit = &ua;
                    break;
                }
            }
        }
        if (method == "Type.has") {
            const bool found_ann = hit != nullptr;
            e->kind = Expr::Boolean;
            e->text = found_ann ? "true" : "false";
            e->constant = Wide{found_ann ? 1 : 0};
            e->type = Type{"bool"};
            e->args.clear();
            e->instance_call.reset();
            e->type_args.reset();
            e->is_place = false;
            return;
        }
        if (!ann_type) { // only `Type.name` passes none, and it returned above
            return;
        }
        const Type opt_type = Type::compose(Type::Optional, *ann_type);
        e->args.clear();
        e->instance_call.reset();
        e->type_args.reset();
        e->is_place = false;
        if (hit && hit->evaluated) {
            e->kind = Expr::Present;
            e->type = opt_type;
            e->args.push_back(clone_constant(*hit->evaluated, e->span));
        } else {
            e->kind = Expr::Null;
            e->type = opt_type;
        }
    }
    // std::reflect's builtins: `reflect_descriptor<T>(): StringView` (T's descriptor text) and
    // `reflect_kind<V>(): u32` (V's FieldKind code). PointerMethod lowering answers per
    // instance (cast_type = T, a parameter in a generic body); a concrete T is checked here.
    void reflect_builtin(E& e, const std::string& name) {
        if (name == "fn_annotation") {
            if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
                s.fail(code,
                       "reflect::fn_annotation<A>(f) takes one type argument and one function path",
                       e->span);
            }
            const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            validate_meta_annotation_type(ann_type, e->span);
            const auto& arg = e->args[0];
            Function* target_fn = nullptr;
            if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
                target_fn = find_function(arg->text, arg->span);
            }
            if (!target_fn) {
                s.fail(
                    "E0805",
                    "`reflect::fn_annotation<A>(f)` requires a function path, not a runtime value",
                    arg ? arg->span : e->span);
            }
            fold_meta_fn_query(e, false, *target_fn, ann_type);
            return;
        }
        if (name == "reflect_type_annotation" || name == "reflect_field_annotation" ||
            name == "reflect_variant_annotation") {
            const bool takes_index = name != "reflect_type_annotation";
            if (const auto* code = BuiltinArgumentError(*e, 2, takes_index ? 1 : 0)) {
                s.fail(code, name + "<T, A> takes two type arguments", e->span);
            }
            const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            const Type ann = ResolveLocalType(program, unit, scopes, (*e->type_args)[1].type, (*e->type_args)[1].span);
            validate_meta_annotation_type(ann, e->span);
            if (!TypeMentionsParameter(t)) {
                if (name == "reflect_field_annotation") {
                    reflect_check(t, e->span);
                } else if (name == "reflect_variant_annotation" && !is_meta_enum(program, t)) {
                    s.fail("E0102",
                           "type " + display_type(t) + " is not an enum (expected an `enum`)",
                           e->span);
                }
            }
            if (takes_index) {
                expression(e->args[0], Type{"usize"});
            }
            e->kind = Expr::PointerMethod;
            e->text = name;
            e->type = Type::compose(Type::Optional, ann);
            e->cast_type = t;
            e->type_args.reset();
            e->is_place = false;
            return;
        }
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            s.fail(code, name + "<T>() takes one type argument", e->span);
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (name == "reflect_descriptor" && t.form != Type::Parameter) {
            reflect_check(t, e->span);
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        if (name == "type_id" || name == "layout_id") {
            const auto id = name == "layout_id" ? LangItem::LayoutId : LangItem::TypeId;
            e->type = LangItemType(program, id, s, e->span);
        } else {
            e->type = name == "reflect_kind" ? Type{"u32"} : StringViewType(program, s, e->span);
        }
        e->cast_type = t;
        e->type_args.reset();
        e->is_place = false;
    }
    // UA.2 / UA.6: std::meta free builtins.
    std::optional<std::string> meta_builtin_name(const std::string& text) const {
        if (scopes.HasLocalRoot(text)) {
            return std::nullopt;
        }
        const auto selected = FindModuleMember(program, unit, text);
        if (!selected) {
            return std::nullopt;
        }
        if (program.builtin_family(*selected->first, selected->second) != BuiltinFamily::Meta) {
            return std::nullopt;
        }
        if (selected->second == "fields" || selected->second == "variants" ||
            selected->second == "methods" || selected->second == "has_hidden" ||
            selected->second == "of" || selected->second == "annotation" ||
            selected->second == "has_annotation") {
            return selected->second;
        }
        return std::nullopt;
    }
    bool meta_builtin(E& e) {
        const auto found = meta_builtin_name(e->text);
        if (!found) {
            return false;
        }
        if (*found == "fields") {
            s.fail("E0805",
                   "'meta::fields<T>()' can only appear as the iterable of a `const for` statement",
                   e->span);
        }
        if (*found == "variants") {
            s.fail(
                "E0805",
                "'meta::variants<E>()' can only appear as the iterable of a `const for` statement",
                e->span);
        }
        if (*found == "methods") {
            s.fail(
                "E0805",
                "'meta::methods<T>()' can only appear as the iterable of a `const for` statement",
                e->span);
        }
        if (*found == "of") {
            if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
                s.fail(code, "meta::of<T>() takes one type argument and no arguments", e->span);
            }
            const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            const auto* type_template = RequireLangStruct(program, LangItem::Type, s, e->span);
            const Type type_inst =
                InstantiateType(program, type_template, nullptr, {t}, &unit, e->span);
            auto zero = make_expr();
            zero->kind = Expr::Integer;
            zero->literal = Expr::Literal::Number;
            zero->text = "0";
            zero->constant = Wide{0};
            zero->type = Type{"u8"};
            zero->span = e->span;
            e->kind = Expr::Initializer;
            e->text = type_inst.name.str();
            e->type = type_inst;
            e->args.clear();
            e->field_names = {"_sealed"};
            e->field_indices = {0};
            e->args.push_back(std::move(zero));
            e->type_args.reset();
            e->is_place = false;
            return true;
        }
        if (*found == "annotation" || *found == "has_annotation") {
            const bool has_only = *found == "has_annotation";
            if (const auto* code = BuiltinArgumentError(*e, 1, 1)) {
                s.fail(code,
                       "meta::" + *found + "<A>(f) takes one type argument and one function path",
                       e->span);
            }
            const Type ann_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            validate_meta_annotation_type(ann_type, e->span);
            const auto& arg = e->args[0];
            Function* target_fn = nullptr;
            if (arg && arg->kind == Expr::Name && !scopes.HasLocalRoot(arg->text)) {
                target_fn = find_function(arg->text, arg->span);
            }
            if (!target_fn) {
                s.fail("E0805",
                       "`meta::" + *found + "<A>(f)` requires a function path, not a runtime value",
                       arg ? arg->span : e->span);
            }
            fold_meta_fn_query(e, has_only, *target_fn, ann_type);
            return true;
        }
        if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
            s.fail(code, "meta::has_hidden<T>() takes one type argument and no arguments", e->span);
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (!is_meta_record(program, t) && !is_self_record_ok(t)) {
            s.fail("E0102",
                   "type " + display_type(t) +
                       " does not implement meta::Record (expected a `struct` or `c struct`)",
                   e->span);
        }
        if (!TypeMentionsParameter(t)) {
            const bool hidden = meta_has_hidden(program, t, module.name);
            e->kind = Expr::Boolean;
            e->text = hidden ? "true" : "false";
            e->constant = Wide{hidden ? 1 : 0};
            e->type = Type{"bool"};
            e->args.clear();
            e->type_args.reset();
            e->is_place = false;
            return true;
        }
        e->kind = Expr::PointerMethod;
        e->text = "meta_has_hidden";
        e->type = Type{"bool"};
        e->cast_type = t;
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    // `memory::size_of<T>()` / `memory::align_of<T>()` (spec section 13 Static assertions and
    // layout queries): a usize constant when `T` is laid out here, else (a generic `T`) the
    // PointerMethod lowering answers per instance (cast_type = T). No unsafe needed.
    void layout_query(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        if (!e->args.empty()) {
            s.fail("E0127", spelled + "<T>() takes no arguments", e->span);
        }
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            s.fail(code, spelled + " takes one type argument: " + spelled + "<T>()", e->span);
        }
        const Type t = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        if (t == Type{"void"} || (t.form == Type::Array && t.length == Type::unsized)) {
            s.fail("E0102", spelled + " needs a sized type; `" + display_type(t) + "` has no size",
                   e->span);
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = Type{"usize"};
        e->cast_type = t;
        e->type_args.reset();
        e->is_place = false;
        e->layout_query = true;
        std::set<std::string> open;
        if (auto laid = layout_type(t, open)) {
            e->constant = Wide(name == "size_of" ? layout_types.alloc_size(*laid)
                                                 : layout_types.alignment(*laid));
        }
    }
    // c-static-assert-ed4: each `.f` of a checked offset_of path links to its field
    // declaration (go-to-def / hover / references), like `x.f` (EditorLinks::IndexMember); OffsetPath
    // already proved every step a visible struct field.
    void index_offset_path(const Expr& path, Type at) {
        if (!program.resolutions) {
            return;
        }
        std::vector<const Expr*> steps;
        for (const Expr* step = &path; step;
             step = step->kind == Expr::Member ? step->args[0].get() : nullptr) {
            steps.push_back(step);
        }
        std::reverse(steps.begin(), steps.end());
        for (const Expr* step : steps) {
            const auto found = program.structures->find(at.name);
            if (at.form != Type::Named || found == program.structures->end()) {
                return;
            }
            const auto& structure = *found->second;
            const auto name = step->kind == Expr::Member ? step->text : step->text.substr(1);
            const auto field = std::find_if(structure.fields.begin(), structure.fields.end(),
                                            [&](const Field& f) { return f.name == name; });
            if (field == structure.fields.end()) {
                return;
            }
            const auto use = MemberAfter(
                s.text, step->kind == Expr::Member ? step->args[0]->span.end : step->span.start);
            if (const auto* owner = FindUnitByModule(program, structure.module_name)) {
                IndexLink(program, s, use, describe(*owner, structure, *field));
            }
            at = field->type;
        }
    }
    // `memory::offset_of<T>(.field.path)`: a usize constant (OffsetPath, D669).
    void offset_query(E& e) {
        if (const auto* code = BuiltinArgumentError(*e, 1)) {
            s.fail(code, "memory::offset_of takes one type argument: memory::offset_of<T>(.f)",
                   e->span);
        }
        if (e->args.size() != 1) {
            s.fail("E0834", "memory::offset_of<T>(.field.path) takes one field path", e->span);
        }
        const Type root = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        const uint64_t offset = OffsetPath(program, unit, root, *e);
        index_offset_path(*e->args[0], root);
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Number;
        e->text = std::to_string(offset);
        e->type = Type{"usize"};
        e->constant = Wide(offset);
        e->args.clear();
        e->type_args.reset();
        e->is_place = false;
        e->layout_query = true;
    }
    // `static_assert(condition, "message");` (spec section 13): a section 5 constant bool;
    // false or not constant = E0835 with the message. A block statement becomes the constant
    // `true` (no code); a module item is checked after the bodies' signatures resolve.
    // keep_operands: the checked condition stays so the LSP can hover the folded layout queries
    // inside it (c-static-assert-ed3 module items, c-raw-mem-ed4 block statements).
    // L3 (D638): `assert(cond)` / `assert(cond, "message")`, a builtin on in every profile:
    // false panics P0009 at the call with the message and the condition's source text. Becomes
    // Expr::PointerMethod "assert" (args = the condition); link_name carries the whole panic
    // text, fixed at compile time (a lazy `$"..."` message waits, hardening-debt L3).
    void assertion(E& e) {
        const bool wrong_count = e->args.empty() || e->args.size() > 2;
        if (wrong_count || (e->args.size() == 2 && (e->args[1]->literal != Expr::Literal::Text ||
                                                    e->args[1]->kind != Expr::Integer))) {
            s.fail(wrong_count ? "E0127" : "E0102",
                   "assert takes a condition and an optional string literal message", e->span);
        }
        expression(e->args[0], Type{"bool"});
        const auto& span = e->args[0]->span;
        std::string condition = s.text.substr(span.start, span.end - span.start);
        for (auto& c : condition) {
            c = c == '\n' || c == '\r' || c == '\t' ? ' ' : c;
        }
        std::string text = "P0009: assertion failed: ";
        text += e->args.size() == 2 ? e->args[1]->text + " (" + condition + ")" : condition;
        e->args.resize(1);
        e->kind = Expr::PointerMethod;
        e->text = "assert";
        e->link_name = text;
        e->type = Type{"void"};
        e->is_place = false;
    }
    // RF2.d.6 (D1099): whether `e` reads a field / element of a literal aggregate (a composite
    // constant's copied tree: `P.x`, `ARR[1]`).
    static bool reads_literal_part(const Expr& e) {
        if (e.kind == Expr::Variant || (e.kind == Expr::PointerMethod &&
                                        (e.text == "distinct_repr" || e.text == "enum_from_raw"))) {
            return true;
        }
        if ((e.kind == Expr::Member || e.kind == Expr::Index) && !e.args.empty() && e.args[0]) {
            const Expr* base = e.args[0].get();
            // Rvalue field and array access materialize the copied literal in a temporary.
            while ((base->kind == Expr::Member || base->kind == Expr::Index ||
                    base->kind == Expr::Temporary) &&
                   !base->args.empty() && base->args[0]) {
                base = base->args[0].get();
            }
            if (base->kind == Expr::Initializer || base->kind == Expr::ArrayLiteral ||
                base->kind == Expr::ArrayRepeat) {
                return true;
            }
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [](const E& arg) { return arg && reads_literal_part(*arg); });
    }
    // UA2 / P1: `e` asks `meta::has_hidden`, a `meta::Type` query, or a generic `const fn`
    // call about a type that mentions a type parameter, so it folds only per instance. A bare
    // generic layout query (`size_of<T>` etc.) stays E0835 (test_static_assert pins it).
    bool asks_generic_query(const Expr& e) const {
        if (e.kind == Expr::PointerMethod && e.text == "meta_has_hidden" &&
            TypeMentionsParameter(e.cast_type)) {
            return true;
        }
        if (e.kind == Expr::Call && e.instance_call && e.instance_call->generic) {
            const Function* g = e.instance_call->generic;
            const bool meta_type_query = g->builtin &&
                                         program.builtin_family(*g) == BuiltinFamily::Meta &&
                                         g->name.starts_with("Type.");
            const bool parametric_arg =
                std::ranges::any_of(e.instance_call->args,
                                    [](const Type& t) { return TypeMentionsParameter(t); }) ||
                (!e.args.empty() && e.args[0] && TypeMentionsParameter(e.args[0]->type));
            if (meta_type_query && parametric_arg) {
                return true;
            }
            if (const_callee(e, true) != nullptr &&
                std::ranges::any_of(e.instance_call->args,
                                    [](const Type& t) { return TypeMentionsParameter(t); })) {
                return true;
            }
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [this](const auto& a) { return a && asks_generic_query(*a); });
    }
    void static_assertion(E& e, bool keep_operands = false) {
        const bool wrong_count = e->args.size() != 2;
        if (wrong_count || e->args[1]->literal != Expr::Literal::Text ||
            e->args[1]->kind != Expr::Integer) {
            s.fail(wrong_count ? "E0127" : "E0102",
                   "static_assert takes a condition and a string literal message", e->span);
        }
        expression(e->args[0], Type{"bool"});
        const std::string& message = e->args[1]->text;
        const bool defer_generic =
            keep_operands && current_function && asks_generic_query(*e->args[0]);
        if (!defer_generic) {
            run_const_calls(e->args[0], "static_assert"); // L-7 slice 3: const fn calls
            if (!e->args[0]->constant && reads_literal_part(*e->args[0])) {
                // RF2.d.6 (D1099): a field / element of a composite constant (`P.x == 1`, its use a
                // copied literal tree) folds through the interpreter; anything else stays E0835.
                const auto hooks = const_generics();
                const auto outcome = const_eval::expression(
                    *e->args[0], [&](const Expr& call) { return const_callee(call, false); },
                    &hooks);
                if (outcome.error.empty() && outcome.value) {
                    e->args[0]->constant = *outcome.value;
                }
            }
        }
        if (!e->args[0]->constant && defer_generic) {
            // UA2: the condition holds per instance (`!meta::has_hidden<Self>()` in a default
            // interface body); the program pass checks it at each conformance / concrete call.
            fn_static_assert_reqs.push_back(
                {current_function, e->args[0].get(), message, module.name});
            e->kind = Expr::Boolean;
            e->text = "true";
            // The instantiator re-checks it in every instance it clones (codegen/instances.cpp),
            // which also covers instances this pass cannot see (a generic conformance's target,
            // a generic caller forwarding its parameter).
            e->link_name = std::string(deferred_static_assert_mark);
            e->type = Type{"bool"};
            e->constant = Wide(1);
            e->is_place = false;
            return;
        }
        if (!e->args[0]->constant) {
            s.fail("E0835", "static_assert condition is not a constant: " + message,
                   e->args[0]->span);
        }
        if (*e->args[0]->constant == 0) {
            s.fail("E0835", "static_assert failed: " + message, e->args[0]->span);
        }
        e->kind = Expr::Boolean;
        e->text = "true";
        if (!keep_operands) {
            e->args.clear();
        }
        e->type = Type{"bool"};
        e->constant = Wide(1);
        e->is_place = false;
    }
    // H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): the byte-level operations, rewritten
    // to Expr::PointerMethod (text = the name, cast_type = the target / element type).
    // `bitcast<U>(v)` / `zeroed<T>()` / `bytes_of[_mut](&v)` / `read_from<T>(bytes, offset)`
    // are safe for Plain types only (E0832); `transmute<U>(v)` is unsafe (E0830) for any type.
    // A size mismatch is E0831; a generic side cannot be sized here, so it is E0831 too (D674).
    static bool byte_operation_name(std::string_view name) {
        static constexpr std::array<std::string_view, 7> names{
            "bitcast", "transmute", "bytes_of", "bytes_of_mut", "zeroed", "c_zeroed", "read_from"};
        return std::find(names.begin(), names.end(), name) != names.end();
    }
    void byte_operation(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        const bool cast = name == "bitcast" || name == "transmute";
        const bool view = name == "bytes_of" || name == "bytes_of_mut";
        if (name == "transmute" && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "'memory::transmute' requires an `unsafe { }` block (the bytes must be a "
                "valid value of the target type); use memory::bitcast for Plain types",
                e->span);
        }
        const size_t want = name == "zeroed" || name == "c_zeroed" ? 0
                            : name == "read_from"                  ? 2
                                                                   : 1;
        if (e->args.size() != want) {
            s.fail("E0127",
                   spelled + " takes " +
                       (want == 0   ? std::string("no arguments")
                        : want == 1 ? std::string("one argument")
                                    : std::string("two arguments: (bytes, offset)")),
                   e->span);
        }
        std::optional<Type> target;
        if (e->type_args) {
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                s.fail(code, spelled + " takes one type argument", e->span);
            }
            target = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        } else if (!view) {
            s.fail("E0127", spelled + " needs its type argument: " + spelled + "<T>(..)", e->span);
        }
        const auto not_plain = [&](const Type& t, Span span) {
            s.fail("E0832",
                   spelled +
                       " needs a Plain type (every bit pattern valid: integers, floats, "
                       "arrays and padding-free structs of them); `" +
                       display_type(t) + "` is not Plain" + PlainFailureTail(program, t),
                   span);
        };
        const auto sized = [&](const Type& t) -> std::optional<uint64_t> {
            std::set<std::string> open;
            if (auto laid = layout_type(t, open)) {
                return layout_types.alloc_size(*laid);
            }
            return std::nullopt;
        };
        Type produced{"void"};
        if (cast) {
            if (!target || *target == Type{"void"}) {
                s.fail("E0102", spelled + " needs a sized target type", e->span);
            }
            expression(e->args[0]);
            const Type& from = e->args[0]->type;
            if (name == "bitcast") {
                if (!PlainType(program, from)) {
                    not_plain(from, e->args[0]->span);
                }
                if (!PlainType(program, *target)) {
                    not_plain(*target, e->span);
                }
            }
            const auto a = sized(from), b = sized(*target);
            // RF1.d (D1027): a side naming a type parameter is sized per instance
            // (byte_cast_instance_error, run by the generic clone pass).
            const bool generic_side =
                (!a && TypeMentionsParameter(from)) || (!b && TypeMentionsParameter(*target));
            if (generic_side) {
                produced = *target;
            } else if (!a || !b || *a != *b) {
                s.fail("E0831",
                       spelled + " needs equal sizes: `" + display_type(from) + "` is " +
                           (a ? std::to_string(*a) + " bytes" : std::string("not sized here")) +
                           ", `" + display_type(*target) + "` is " +
                           (b ? std::to_string(*b) + " bytes" : std::string("not sized here")),
                       e->span);
            }
            produced = *target;
        } else if (view) {
            const bool mut = name == "bytes_of_mut";
            expression(e->args[0]);
            const Type& reference = e->args[0]->type;
            if (mut ? reference.form != Type::MutableReference : !reference.reference()) {
                s.fail("E0102",
                       spelled + " takes " + (mut ? "a `&mut` reference" : "a reference") + ": " +
                           spelled + (mut ? "(&mut v)" : "(&v)"),
                       e->args[0]->span);
            }
            const Type& pointee = *reference.element;
            if (target && *target != pointee) {
                s.fail("E0102",
                       spelled + "<" + display_type(*target) + "> takes a reference to `" +
                           display_type(*target) + "`",
                       e->args[0]->span);
            }
            if (!PlainType(program, pointee)) {
                not_plain(pointee, e->args[0]->span);
            }
            target = pointee;
            produced = Type::compose(mut ? Type::MutableReference : Type::SharedReference,
                                     Type::array(Type{"u8"}, Type::unsized));
        } else if (name == "c_zeroed") {
            std::set<std::string> open;
            if (const auto why = ZeroValidFailure(program, *target, open); !why.empty()) {
                s.fail("E0832",
                       spelled +
                           " needs a type whose all-zero bytes are a valid value (numbers, "
                           "nullable pointers, c enums, records and arrays of them; padding "
                           "is fine); `" +
                           display_type(*target) + "` is not: " + why,
                       e->span);
            }
            produced = *target;
        } else {
            if (!PlainType(program, *target)) {
                not_plain(*target, e->span);
            }
            if (name == "read_from") {
                expression(e->args[0], Type::compose(Type::SharedReference,
                                                     Type::array(Type{"u8"}, Type::unsized)));
                expression(e->args[1], Type{"usize"});
            }
            produced = *target;
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = produced;
        e->cast_type = *target;
        e->type_args.reset();
        e->is_place = false;
    }
    // H2.2a slice 2 + H2.2b: the compiler-provided `std::memory` functions (history.md#raw-memory
    // Unsafe operations rows 5 / 6, Provenance lowering). Rewritten to Expr::PointerMethod
    // (text = the function name, args as written); false for any other call.
    // SA.6 slice 3 (D-C296): calls bind by the `@runtime::builtin` declaration (std::memory::core
    // declares them bodiless; the facade re-exports them), not by a name list.
    bool memory_intrinsic_declared(const Module& owner, const std::string& name) const {
        const auto family = program.builtin_family(owner, name);
        return family == BuiltinFamily::Memory || family == BuiltinFamily::Arch ||
               family == BuiltinFamily::Hint || family == BuiltinFamily::Reflect;
    }
    std::optional<std::string> memory_intrinsic_name(const std::string& text) {
        // H2.3c: `uninit_value<T>()` = a T with no store (Uninit.new's body); std::memory only.
        // GE.1b: std::memory's own bodies name its operations unqualified (`forget(..)`).
        if (text.find('.') == std::string::npos && memory_intrinsic_declared(module, text)) {
            return text;
        }
        // An import binds by the declaration it names (`import std::memory::size_of;`), exactly
        // like the qualified spelling; a local of that name shadows it.
        if (scopes.HasLocalRoot(text)) {
            return std::nullopt;
        }
        auto selected = FindModuleMember(program, unit, text);
        if (!selected && (text == "size_of" || text == "align_of" || text == "offset_of") &&
            !ModuleShadowsName(unit, text)) {
            selected = FindModuleMember(program, unit, "$" + text);
        }
        if (!selected || !memory_intrinsic_declared(*selected->first, selected->second)) {
            return std::nullopt;
        }
        return selected->second;
    }
    // R5.1b (history.md#r5-alloc-collections): the raw allocation trio. `alloc(size, align): u8*?`
    // is safe (None on failure); `free(p, size, align)` / `realloc(p, old, align,
    // new): u8*?` are unsafe (p must come from this trio with the same size + align). A
    // constant align that is not a power of two is E0844; a runtime one panics P0010.
    void raw_allocation(E& e, const std::string& name) {
        const std::string spelled = "memory::" + name;
        if (name != "alloc" && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "'" + spelled +
                    "' requires an `unsafe { }` block (the pointer must come from "
                    "memory::alloc / realloc with the same size and align)",
                e->span);
        }
        if (e->type_args) {
            s.fail("E0127", spelled + " takes no type arguments", e->span);
        }
        const size_t want = name == "alloc" ? 2 : name == "free" ? 3 : 4;
        if (e->args.size() != want) {
            s.fail("E0127", spelled + " takes " + std::to_string(want) + " arguments", e->span);
        }
        const auto byte_pointer = Type::compose(Type::Pointer, Type{"u8"});
        size_t align_at = 1;
        if (name != "alloc") {
            expression(e->args[0], byte_pointer);
            align_at = 2;
        }
        for (size_t i = name == "alloc" ? 0 : 1; i < want; ++i) {
            expression(e->args[i], Type{"usize"});
        }
        if (const auto& align = e->args[align_at]->constant) {
            const Wide value = *align;
            if (value <= 0 || (value & (value - 1)) != 0) {
                s.fail("E0844", spelled + " alignment must be a power of two (1, 2, 4, ..)",
                       e->args[align_at]->span);
            }
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = name == "free" ? Type{"void"} : Type::compose(Type::Optional, byte_pointer);
        e->is_place = false;
    }
    bool memory_intrinsic(E& e, const std::optional<Type>& expected = std::nullopt) {
        const auto found = memory_intrinsic_name(e->text);
        if (!found) {
            return false;
        }
        const std::string& name = *found;
        if (name == "size_of" || name == "align_of") {
            layout_query(e, name);
            return true;
        }
        if (name == "offset_of") {
            offset_query(e);
            return true;
        }
        if (byte_operation_name(name)) {
            byte_operation(e, name);
            return true;
        }
        if (name == "has_feature") {
            has_feature_call(e);
            return true;
        }
        if (name == "reflect_descriptor" || name == "reflect_kind" || name == "type_id" ||
            name == "layout_id" || name == "type_name" || name == "reflect_type_annotation" ||
            name == "reflect_field_annotation" || name == "reflect_variant_annotation" ||
            name == "fn_annotation") {
            reflect_builtin(e, name);
            return true;
        }
        if (name == "uninit_value") {
            if (const auto* code = BuiltinArgumentError(*e, 1, 0)) {
                s.fail(code, "uninit_value<T>() takes one type argument", e->span);
            }
            e->kind = Expr::PointerMethod;
            e->type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            e->cast_type = e->type;
            e->type_args.reset();
            e->is_place = false;
            return true;
        }
        if (name == "black_box") {
            if (e->args.size() != 1) {
                s.fail("E0127", "hint::black_box takes one argument", e->span);
            }
            std::optional<Type> explicit_type;
            if (e->type_args) {
                if (const auto* code = BuiltinArgumentError(*e, 1)) {
                    s.fail(code, "hint::black_box takes at most one type argument", e->span);
                }
                explicit_type = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
            }
            const auto inner_expected = explicit_type ? explicit_type : expected;
            expression(e->args[0], inner_expected);
            const Type result_type = explicit_type ? *explicit_type : e->args[0]->type;
            if (result_type.name == "void") {
                s.fail("E0102", "hint::black_box cannot take void", e->span);
            }
            e->kind = Expr::PointerMethod;
            e->text = "black_box";
            e->type = result_type;
            e->cast_type = result_type;
            e->type_args.reset();
            e->is_place = false;
            return true;
        }
        if (name == "alloc" || name == "free" || name == "realloc") {
            raw_allocation(e, name);
            return true;
        }
        const bool maker = name == "with_exposed_provenance" || name == "without_provenance";
        const std::string spelled = "memory::" + name;
        if (name != "forget" && unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "'" + spelled + "' requires an `unsafe { }` block (" +
                    (maker ? "the address must belong to an exposed allocation or "
                             "non-Agni memory"
                           : "both ranges must be live and aligned for count elements") +
                    ")",
                e->span);
        }
        const size_t want = maker || name == "forget" ? 1 : 3;
        if (e->args.size() != want) {
            s.fail("E0127",
                   spelled + (want == 1 ? " takes one argument" : " takes three arguments"),
                   e->span);
        }
        std::optional<Type> element;
        if (e->type_args) {
            if (const auto* code = BuiltinArgumentError(*e, 1)) {
                s.fail(code, spelled + " takes one type argument", e->span);
            }
            element = ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
        } else if (maker) {
            s.fail("E0127", spelled + " needs the pointee type: " + spelled + "<T>(address)",
                   e->span);
        }
        Type call_type{"void"};
        if (maker) {
            expression(e->args[0], Type{"usize"});
            call_type = Type::compose(Type::Pointer, *element);
        } else if (name == "forget") {
            if (element) {
                expression(e->args[0], *element);
            } else {
                expression(e->args[0]);
            }
            // D584: a Linear value ends only through its consuming API, never a safe leak.
            // D659: checked on the value's whole type, so wrapping it does not hide it.
            std::optional<std::unordered_set<std::string_view>> seen;
            if (holds_linear(e->args[0]->type, seen)) {
                s.fail("E0102",
                       "memory::forget cannot end a Linear value (or one holding a Linear "
                       "value); use its consuming API",
                       e->span);
            }
            // D1092: only drop glue can release optional linear fields and
            // cancel opaque frames. A safe leak would skip it.
            if (e->args[0]->type.contains_released_linear()) {
                s.fail("E0102",
                       "memory::forget cannot end a value whose cleanup may release a Linear "
                       "value; let it drop",
                       e->span);
            }
        } else {
            // copy(src: const T*, dst: T*, count) / set_bytes(dst: T*, value: u8, count).
            const bool fill = name == "set_bytes";
            if (element) {
                expression(e->args[0],
                           Type::compose(fill ? Type::Pointer : Type::ConstPointer, *element));
            } else {
                expression(e->args[0]);
                if (!e->args[0]->type.pointer()) {
                    s.fail("E0102", spelled + " takes a pointer first", e->args[0]->span);
                }
                element = *e->args[0]->type.element;
            }
            if (fill && e->args[0]->type.form != Type::Pointer) {
                s.fail("E0102", "memory::set_bytes writes; it needs a `T*`, not `const T*`",
                       e->args[0]->span);
            }
            if (*element == Type{"void"}) {
                s.fail("E0102",
                       spelled + " needs a sized pointee; cast `void*` with cast<u8>() first",
                       e->span);
            }
            if (fill) {
                expression(e->args[1], Type{"u8"});
            } else {
                expression(e->args[1], Type::compose(Type::Pointer, *element));
            }
            expression(e->args[2], Type{"usize"});
        }
        e->kind = Expr::PointerMethod;
        e->text = name;
        e->type = call_type;
        e->type_args.reset();
        e->is_place = false;
        return true;
    }
    void invalidate_hint(const Expr* e) const {
        if (!hint_cache[0].empty()) {
            hint_cache[0].erase(e);
        }
        if (!hint_cache[1].empty()) {
            hint_cache[1].erase(e);
        }
    }
    void invalidate_hint_tree(const Expr& e) const {
        invalidate_hint(&e);
        for (const auto& arg : e.args) {
            if (arg) {
                invalidate_hint_tree(*arg);
            }
        }
    }
    E make_expr() const {
        auto out = crux::make_expr();
        // Evict any stale cache entry from a previously freed Expr at this same address.
        invalidate_hint(out.get());
        return out;
    }
    E make_caller(Span span, const Type& caller_type) const {
        auto out = synthesize_caller(span, caller_type, current_function);
        invalidate_hint_tree(*out);
        return out;
    }
    E clone_constant(const Expr& e, Span span) const {
        auto out = clone_constant_expr(e, span);
        invalidate_hint_tree(*out);
        return out;
    }
    void clear_hint_cache() {
        hint_cache[0].clear();
        hint_cache[1].clear();
    }
    void array_base(E& e) {
        allow_unsized = true;
        expression(e);
        allow_unsized = false;
        if (e->type.pointer()) {
            pointer_operator(e->span);
        }
        array_place(e);
    }
    // Spec 15 Raw memory rule 10: no pointer operators (`p + n`, `p[i]`); one spelling.
    [[noreturn]] void pointer_operator(Span span) {
        s.fail("E0830",
               "raw pointers have no operators; note: use `p.add(n)` (unsafe) to offset and "
               "`*p` in `unsafe { }` to access",
               span);
    }
    // `base.slice(start, end)`. A view operand keeps its mutability unless a Slice is expected
    // (shared reborrow); an array place gives a Slice unless a SliceMut is expected and the place
    // is mutable. Statically bad ranges on fixed arrays are E0501, others panic at run time.
    // L1 (D632): `xs[a..b]` (args base, start [, end]; no end = the length). `access`: -1 =
    // from the expected type, 0 = `&xs[..]` (shared), 1 = `&mut xs[..]` (exclusive).
    void subslice(E& e, const std::optional<Type>& expected, int access = -1) {
        allow_unsized = true;
        {
            BorrowRoot borrow(borrowed_root, e->args[0].get());
            expression(e->args[0]);
        }
        allow_unsized = false;
        if (viewed_text(e->args[0]->type)) {
            text_slice(e, access);
            return;
        }
        const Type operand = e->args[0]->type;
        array_place(e->args[0]);
        if (!operand.reference()) {
            refuse_packed_borrow(*e->args[0], "a view (`slice`)");
            if (foreign_root(*e->args[0]) >= 0) {
                // The view is a safe reference to C storage (spec 14): same rule as `&g`.
                s.fail("E0601",
                       "a safe view of C storage cannot be formed; take `&raw` / `&raw mut` in "
                       "an `unsafe { }` block",
                       e->span);
            }
        }
        const Type base = e->args[0]->type;
        bool mutable_view = false;
        if (operand.reference()) {
            mutable_view =
                operand.form == Type::MutableReference &&
                !(expected && expected->slice() && expected->form == Type::SharedReference);
        } else {
            mutable_view = expected && expected->slice() &&
                           expected->form == Type::MutableReference && e->args[0]->mutable_place;
        }
        if (access >= 0) {
            mutable_view = access == 1;
            const bool writable = operand.reference() ? operand.form == Type::MutableReference
                                                      : e->args[0]->mutable_place;
            if (mutable_view && !writable && !mutable_index(*e->args[0])) {
                s.fail("E0104", "an exclusive view requires a mutable place", e->span);
            }
        }
        check_index_operand(e->args[1]);
        if (e->args.size() > 2) {
            check_index_operand(e->args[2]);
        }
        if (base.length != Type::unsized) {
            const auto length = static_cast<Wide>(base.length);
            const auto& start = e->args[1]->constant;
            const WideConstant end =
                e->args.size() > 2 ? e->args[2]->constant : WideConstant{length};
            if ((start && *start > length) || (end && *end > length) ||
                (start && end && *start > *end)) {
                s.fail("E0501", "constant slice range is out of bounds for " + base.name, e->span);
            }
        }
        e->kind = Expr::Subslice;
        e->type = Type::compose(mutable_view ? Type::MutableReference : Type::SharedReference,
                                Type::array(*base.element, Type::unsized));
    }
    static bool viewed_text(const Type& type) {
        const Type* viewed = &type;
        while (viewed->reference() || viewed->form == Type::Owner) {
            viewed = viewed->element.get();
        }
        return viewed->string_view();
    }
    // L1 slice 4 (D632, D-C267): `s[a..b]` on a `StringView` is a `StringView` of bytes
    // `a..b`. Checked as the byte view `s.bytes()[a..b]` (a Cast, as `bytes()` is) cast back to
    // text; the Subslice's `text` "utf8" makes lowering also check that both ends fall on a
    // scalar boundary (else P0006, like an out-of-range bound). Text views are read-only.
    void text_slice(E& e, int access) {
        if (access == 1) {
            s.fail("E0104", "a `StringView` is read-only; `&mut s[a..b]` has no text form",
                   e->span);
        }
        dereference(e->args[0]);
        const Type text = e->args[0]->type;
        auto bytes = make_expr();
        bytes->kind = Expr::Cast;
        bytes->span = e->args[0]->span;
        bytes->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
        bytes->args.push_back(std::move(e->args[0]));
        e->args[0] = std::move(bytes);
        dereference_one(e->args[0]);
        check_index_operand(e->args[1]);
        if (e->args.size() > 2) {
            check_index_operand(e->args[2]);
        }
        e->kind = Expr::Subslice;
        e->text = "utf8";
        e->type = Type::compose(Type::SharedReference, Type::array(Type{"u8"}, Type::unsized));
        auto back = make_expr();
        back->kind = Expr::Cast;
        back->span = e->span;
        back->type = text;
        back->args.push_back(std::move(e));
        e = std::move(back);
    }
    // R5.8a (D615-D617, D-C208): a call to a `params` fn. One trailing argument
    // already a view (`Slice<T>`, or `T` unbound) or written `&arr` / `&[..]` passes through;
    // a bare `T[N]` is refused (a borrow is written, spec 4); otherwise every trailing argument
    // becomes an element of a caller temp array (`&[a, b, ..]`, typed in the Borrow case).
    void params_arguments(E& e, const Function& f) {
        const size_t last = f.parameters.size() - 1;
        const Type& view = f.parameters[last].type;
        const Type& element = *view.element->element;
        if (e->args.size() == f.parameters.size()) {
            auto& arg = e->args[last];
            if (arg->kind == Expr::Borrow && !arg->params_pack) {
                if (arg->args[0]->kind == Expr::ArrayLiteral) {
                    // HX1.4 (L422): the pack is a shared view; a written `&mut [..]` would
                    // silently turn shared, so it is refused.
                    if (arg->text == "&mut") {
                        s.fail("E0102",
                               "a `params` argument list is a shared view; note: write `&[..]`",
                               arg->span);
                    }
                    arg->params_pack = true; // `f(&[a, b])`: the written element form
                    return;
                }
                if (const auto told = hint(arg->args[0]);
                    told && told->form == Type::Array && told->length != Type::unsized) {
                    return; // `f(&arr)` (pass-through wins over a slice element, D616)
                }
            }
            if (const auto told = hint(arg)) {
                if (told->slice() && (!element.slice() || *told == view)) {
                    return; // `f(view)`
                }
                if (told->form == Type::Array && told->length != Type::unsized &&
                    element.form != Type::Array && arg->kind != Expr::ArrayLiteral) {
                    std::string message = "a fixed array is not a `params` view; note: write `&";
                    message += arg->kind == Expr::Name ? arg->text : std::string("arr");
                    message += "` to pass it";
                    s.fail("E0102", message, arg->span);
                }
            }
        }
        auto literal = make_expr();
        literal->kind = Expr::ArrayLiteral;
        literal->span = last < e->args.size()
                            ? Span{e->args[last]->span.start, e->args.back()->span.end}
                            : e->span;
        for (size_t i = last; i < e->args.size(); ++i) {
            literal->args.push_back(std::move(e->args[i]));
        }
        e->args.resize(last);
        auto pack = make_expr();
        pack->kind = Expr::Borrow;
        pack->text = "&";
        pack->span = literal->span;
        pack->params_pack = true;
        pack->args.push_back(std::move(literal));
        e->args.push_back(std::move(pack));
    }
    // R5.8a (D615, D617, D619): `&[a, b, ..]` of a `params` call. Each element is checked
    // against the view's element type like an array literal element (literal typing, no extra
    // conversions); with no expected element (a generic `T` still unbound) the first element
    // types the rest. The array is a caller temporary that lives for the call; the result is
    // always a `Slice<T>` view of it.
    void params_pack(E& e, const std::optional<Type>& expected) {
        auto& literal = e->args[0];
        std::optional<Type> element;
        if (expected && expected->slice()) {
            element = *expected->element->element;
        }
        for (auto& item : literal->args) {
            expression(item, element);
            if (!element) {
                element = item->type;
            }
        }
        if (!element) {
            s.fail("E0102",
                   "cannot infer the element type of an empty `params` argument list; write the "
                   "type argument explicitly",
                   e->span);
        }
        literal->type = Type::array(*element, literal->args.size());
        auto temporary = make_expr();
        temporary->kind = Expr::Temporary;
        temporary->span = literal->span;
        temporary->type = literal->type;
        temporary->symbol = symbols_.FreshId(temporary->span);
        temporary->is_place = true;
        temporary->args.push_back(std::move(literal));
        e->args[0] = std::move(temporary);
        e->text = "&";
        e->type = Type::compose(Type::SharedReference, Type::array(*element, Type::unsized));
    }
    void array_place(E& e) {
        for (size_t deref_steps = 0;; ++deref_steps) {
            dereference(e);
            // H7.3: `v[i]` reads / writes lane i of a Simd (spec SIMD rule 2).
            if (e->type.form == Type::Array || e->type.simd()) {
                break;
            }
            if (deref_steps >= max_deref_steps || !try_deref_step(e, e->span)) {
                s.fail("E0102", "type '" + display_type(e->type) + "' is not an array or slice",
                       e->span);
            }
        }
        if (!e->is_place) {
            auto temporary = make_expr();
            temporary->kind = Expr::Temporary;
            temporary->span = e->span;
            temporary->type = e->type;
            temporary->symbol = symbols_.FreshId(temporary->span);
            temporary->is_place = true;
            temporary->args.push_back(std::move(e));
            e = std::move(temporary);
        }
    }
    // A generic method's result binds only at the checked call (D468): no hint when it
    // mentions the method's parameters.
    // A method of a generic struct (D476) whose only generics are the owner's: the receiver's
    // instance binds them, so `u.as_mut_ptr().cast<U>()` chains (h2-4a-checks).
    std::optional<Type> method_hint(const Function* f, const std::optional<Type>& receiver = {},
                                    const TypeArguments* type_args = nullptr) {
        if (!f) {
            return {};
        }
        if (!f->generics.empty() && NeedsSubstitution(f->result)) {
            if (!receiver || f->parameters.empty()) {
                return {};
            }
            size_t method_params = 0;
            for (size_t gi = f->owner_generics; gi < f->generics.size(); ++gi) {
                if (!f->generics[gi].name.starts_with("$Fn")) {
                    ++method_params;
                }
            }
            const bool explicit_method_args =
                type_args && !type_args->empty() &&
                (type_args->size() == method_params ||
                 type_args->size() == f->generics.size() - f->owner_generics);
            if (f->generics.size() != f->owner_generics && !explicit_method_args) {
                return {};
            }
            Type pattern = f->parameters[0].type, told = *receiver;
            while (pattern.reference() || pattern.form == Type::Owner) {
                pattern = *pattern.element;
            }
            while (told.reference() || told.form == Type::Owner) {
                told = *told.element;
            }
            Bindings bound(f->generics.size());
            if (!unify(*f, pattern, told, bound)) {
                return {};
            }
            if (explicit_method_args) {
                for (size_t i = 0; i < method_params; ++i) {
                    const auto& w = (*type_args)[i];
                    if (w.value) {
                        return {};
                    }
                    bound[f->owner_generics + i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
                }
            }
            if (mentions_unbound(*f, f->result, bound)) {
                return {};
            }
            return substitute(*f, f->result, bound);
        }
        return f->result;
    }
    // R4b b3 (spec 8): the variant of error enum `outer` declared `wraps inner` (exact nominal
    // type), else -1. One step only: a chain (`outer` wraps W, W wraps `inner`) is E0305.
    static int direct_wrap(const Enumeration* enumeration, const Type& inner) {
        if (!enumeration) {
            return -1;
        }
        for (size_t v = 0; v < enumeration->variants.size(); ++v) {
            const auto& variant = enumeration->variants[v];
            if (variant.wraps && variant.fields[0].type == inner) {
                return static_cast<int>(v);
            }
        }
        return -1;
    }
    int wrap_variant(const Type& outer, const Type& inner, Span span) {
        const auto* enumeration = wrapping_enum(outer);
        const auto direct = direct_wrap(enumeration, inner);
        if (!enumeration || direct >= 0) {
            return direct;
        }
        for (const auto& variant : enumeration->variants) {
            const auto* middle = variant.wraps ? wrapping_enum(variant.fields[0].type) : nullptr;
            for (const auto& step : middle ? middle->variants : std::vector<Variant>{}) {
                if (step.wraps && step.fields[0].type == inner) {
                    s.fail("E0305",
                           "wrapping is one step only: `" + display_type(outer) + "." +
                               variant.name + "` wraps " + display_type(variant.fields[0].type) +
                               ", which wraps " + display_type(inner) +
                               "; map the error explicitly (.map_error)",
                           span);
                }
            }
        }
        return -1;
    }
    const Enumeration* wrapping_enum(const Type& type) const {
        if (type.form != Type::Named) {
            return nullptr;
        }
        auto found = program.enumerations->find(type.name);
        return found == program.enumerations->end() ? nullptr : found->second;
    }
    // `return r;` / `=> r` with `r: Result<T, E>` in a `fails Outer` fn whose `Outer` wraps E
    // (D-C211: any such expression, not only calls) = `return ok(try r);` (void T: `try r;
    // return ok();`), so the wrap is the one `try` lowers.
    bool wrap_return(Stmt& st) {
        if (!st.expr || result.form != Type::Result ||
            (st.expr->kind == Expr::Call && (st.expr->text == "ok" || st.expr->text == "err"))) {
            return false;
        }
        const auto given = hint(st.expr);
        if (!given || given->form != Type::Result || *given->element != *result.element ||
            *given->error == *result.error ||
            wrap_variant(*result.error, *given->error, st.expr->span) < 0) {
            return false;
        }
        const auto span = st.expr->span;
        auto attempt = make_expr();
        attempt->kind = Expr::Try;
        attempt->text = "$return";
        attempt->span = span;
        attempt->args.push_back(std::move(st.expr));
        auto made = make_expr();
        made->kind = Expr::Call;
        made->text = "ok";
        made->span = span;
        if (result.element->name != "void" || result.element->form != Type::Named) {
            made->args.push_back(std::move(attempt));
            st.expr = std::move(made);
            return false;
        }
        auto first = make_stmt();
        first->kind = Stmt::Expression;
        first->span = span;
        first->expr = std::move(attempt);
        auto last = make_stmt();
        last->kind = Stmt::Return;
        last->span = st.span;
        last->expr = std::move(made);
        st.kind = Stmt::Block;
        st.statements.push_back(std::move(first));
        st.statements.push_back(std::move(last));
        return true;
    }
    // R4c c7 (spec 11 Operators): MethodCall nodes made from an operator on a user type, each
    // with the std::ops conformance method the operand types chose.
    std::unordered_map<const Expr*, Function*> operator_methods;
    // L-6 (D1045): the `Flags<E>` instance a `.a | ..` left variant literal is checked as.
    std::unordered_map<const Expr*, Type> flag_receivers;
    void site_expression(E& e, const Type& type, const Function* callee = nullptr,
                         size_t argument = 0) {
        struct Restore {
            ConversionSite& site;
            ConversionSite outer;
            ~Restore() {
                site = outer;
            }
        } restore{cast_site, cast_site};
        // Follow only the declared input(s) of a returned call through nested
        // calls. Other arguments can still borrow a local for the call.
        const bool returned =
            !callee ||
            (cast_site.returned && (callee->borrow_source == argument ||
                                    (callee->borrow_sources_more &&
                                     std::ranges::find(*callee->borrow_sources_more, argument) !=
                                         callee->borrow_sources_more->end())));
        cast_site = {e.get(), &e, callee, returned};
        expression(e, type);
    }
    void check_move(Expr& move) {
        const auto& value = *move.args[0];
        if (!value.type.copyable() && !value.is_place) {
            s.fail("E0106", "move requires an existing noncopyable place", move.span);
        }
        move.type = value.type;
        move.constant = value.constant;
        move.floating_constant = value.floating_constant;
        record_partial_move(value);
    }
    // L-DX.2: only the value delivered to the caller moves. Check first, so a call named
    // ok or err stays a call and a copyable projection of an owner stays a copy.
    void move_return_value(E& e) {
        visit_return_move_targets(e, [&](E& leaf) {
            if (!leaf->is_place || leaf->type.copyable() || !return_move_place(*leaf)) {
                return;
            }
            auto move = make_expr();
            move->kind = Expr::Move;
            move->text = "move";
            move->span = leaf->span;
            move->args.push_back(std::move(leaf));
            check_move(*move);
            leaf = std::move(move);
        });
    }
    // R9 step 3 (docs/history.md#async 2.1): what an `async fn` may declare before the
    // transform handles it; its body checks like a sync body with `result` = the declared one.
    void async_signature(const Function& f) {
        if (f.result.contains_borrow()) {
            s.fail("E0901",
                   "an `async fn` returning a borrow is not implemented yet; return an owned value",
                   f.span);
        }
        EnsureAsyncOperation(program, unit, s, f); // the transform lays out every async fn's frame, called or not
    }
    // L10.6b: resolve an Operation type (`async fn` frame, generic instance, or
    // `std::task::Operation` impl) into its Output type, poll link_name, and optional InstanceCall.
    void resolve_operation(const Type& op, Span expr_span, Span err_span, const char* construct,
                           Type& out_type, InternedString& out_link,
                           std::shared_ptr<const InstanceCall>& out_call) {
        if (op.form == Type::Named) {
            if (auto found = program.structures->find(op.name);
                found != program.structures->end() && found->second->async_fn) {
                out_type = found->second->async_fn->result;
                // R9 step 4: the poll the state machine calls (lowering await_binding).
                if (const auto* poll = found->second->async_fn->async_poll) {
                    out_link = poll->link_name;
                }
                return;
            }
            if (auto found = program.structures->find(op.name);
                found != program.structures->end() && found->second->instance_of &&
                found->second->instance_of->async_fn) {
                // R9 s5: an instance of a generic async fn's operation (`await run<B>(t)`):
                // its result with the instance's args bound, polled by the template's poll
                // instantiated with them (the instantiator lays that frame out per instance).
                const auto& instance = *found->second;
                const Function& async_fn = *instance.instance_of->async_fn;
                Bindings bound;
                for (const auto& argument : instance.instance_args) {
                    bound.emplace_back(argument);
                }
                Type made = substitute(async_fn, async_fn.result, bound);
                if (made.form == Type::Result && !program.enumerations->contains(made.name)) {
                    made = ResolveResultShape(program, unit, made, expr_span);
                }
                out_type = std::move(made);
                if (const auto* poll = async_fn.async_poll) {
                    auto call = std::make_shared<InstanceCall>();
                    call->generic = poll;
                    call->args = instance.instance_args;
                    if (!TypeMentionsParameter(op)) {
                        out_link = instance_link_name(poll->link_name, call->args);
                    }
                    out_call = std::move(call);
                    {
                        const EffectCaptureScope fx_scope(program);
                        if (auto effect = fx_scope.Recorder()) {
                            effect->FunctionArgs(SummaryEffect::kAsyncPoll, *poll, out_call->args, !TypeMentionsParameter(op));
                        }
                    }
                }
                return;
            }
            if (const auto* operation = program.lang_interface(LangItem::Operation);
                operation && SatisfiesInterface(program, op, operation)) {
                if (auto leaf = program.structures->find(op.name);
                    leaf != program.structures->end()) {
                    const auto& structure = *leaf->second;
                    const auto* methods = structure.interface_methods.get();
                    out_link =
                        methods && methods->contains("poll")
                            ? methods->at("poll").first->link_name
                            : "crux_fn_" + structure.module_name + '$' + structure.name + ".poll";
                    // RF2.d.6 (Rhift F-046): a concrete instance (`await GenOp<Tag> { .. }`)
                    // polls its template's `poll` instantiated with the instance's args, like
                    // a bound call on the instance (D479).
                    // R9 s5 (Rhift F-046 rest): in a generic body (`await GenOp<B> { .. }`) the
                    // args are parametric; each instance's clone substitutes them.
                    const Function* poll = nullptr;
                    const bool concrete = !TypeMentionsParameter(op);
                    if (structure.instance_of) {
                        const std::string key = ConformanceKey(program, op);
                        if (auto met =
                                program.conformance_methods.find({operation, key, "", "poll"});
                            met != program.conformance_methods.end()) {
                            poll = met->second.first;
                        }
                        if (!poll) {
                            poll = find_method(op, "poll", expr_span);
                        }
                    }
                    if (poll && !poll->link_name.empty() &&
                        poll->generics.size() == structure.instance_args.size()) {
                        auto call = std::make_shared<InstanceCall>();
                        call->generic = poll;
                        call->args = structure.instance_args;
                        if (concrete) {
                            out_link = instance_link_name(poll->link_name, call->args);
                        }
                        out_call = std::move(call);
                        {
                            const EffectCaptureScope fx_scope(program);
                            if (auto effect = fx_scope.Recorder()) {
                                effect->FunctionArgs(SummaryEffect::kOperationPoll, *poll, out_call->args, concrete);
                            }
                        }
                    } else if (structure.instance_of || !structure.generics.empty()) {
                        s.fail("E0901",
                               "awaiting an instance of a generic operation type is not "
                               "implemented yet; bind it in a non-generic leaf",
                               expr_span);
                    }
                }
                GenericParam bound;
                bound.name = "O";
                bound.interfaces.push_back({&unit, operation});
                Type parameter{"O"};
                parameter.form = Type::Parameter;
                out_type = project_associated(program, bound, op,
                                              projection_type(parameter, "Output", false));
                return;
            }
        }
        if (op.form == Type::Parameter) {
            if (const auto* operation = program.lang_interface(LangItem::Operation);
                operation && SatisfiesInterface(program, op, operation)) {
                GenericParam bound;
                bound.name = "O";
                bound.interfaces.push_back({&unit, operation});
                Type parameter{"O"};
                parameter.form = Type::Parameter;
                out_type = project_associated(program, bound, op,
                                              projection_type(parameter, "Output", false));
                return;
            }
        }
        s.fail("E0921",
               std::string("`") + construct +
                   "` needs an operation (an `async fn` call or a std::task::Operation value), "
                   "found " +
                   display(op),
               err_span);
    }
    E make_async_let_condition(Type out_type, InternedString out_link,
                               std::shared_ptr<const InstanceCall> out_call, Span span) {
        auto cond = make_expr();
        cond->kind = Expr::Call;
        cond->text = "$async_let";
        cond->span = span;
        cond->type = std::move(out_type);
        cond->link_name = out_link;
        cond->instance_call = std::move(out_call);
        if (const auto* cx = program.lang_struct(LangItem::Context); cx && program.structures) {
            std::string key = cx->type.name.str();
            const auto tail = key.rfind(cx->name);
            if (tail != std::string::npos) {
                key.replace(tail, cx->name.size(), "CancelScope");
            } else {
                key = "CancelScope";
            }
            if (auto cs_it = program.structures->find(key); cs_it != program.structures->end()) {
                const Structure& cs_struct = *cs_it->second;
                const Function* fn_new = nullptr;
                const Function* fn_scope = nullptr;
                for (const auto& u : program.units) {
                    if (u->module.name != cs_struct.module_name) {
                        continue;
                    }
                    for (const auto& f : u->module.functions) {
                        if (f.name == "CancelScope.new") {
                            fn_new = &f;
                        } else if (f.name == "CancelScope.scope") {
                            fn_scope = &f;
                        }
                    }
                    break;
                }
                if (fn_new && fn_scope) {
                    auto call_new = make_expr();
                    call_new->kind = Expr::Call;
                    call_new->span = span;
                    call_new->type = fn_new->result;
                    call_new->link_name = fn_new->link_name;
                    cond->args.push_back(std::move(call_new));

                    auto call_scope = make_expr();
                    call_scope->kind = Expr::Call;
                    call_scope->span = span;
                    call_scope->type = fn_scope->result;
                    call_scope->link_name = fn_scope->link_name;
                    cond->args.push_back(std::move(call_scope));
                }
            }
        }
        return cond;
    }
    // `await op`: only in an `async fn` (E0920); `op` is an `async fn` call's operation or a
    // value whose type implements std::task::Operation (E0921); the result is the operation's
    // (`R fails E` stays a result: `try await`).
    void await_expression(E& e) {
        if (!current_function || !current_function->async_function) {
            s.fail("E0920",
                   "`await` is allowed only in an `async fn`; a sync caller runs the operation "
                   "with an executor (`task::block_on(op)`)",
                   e->span);
        }
        const bool saved_allow_al = allow_async_let_await;
        allow_async_let_await = e->args[0] && e->args[0]->kind == Expr::Name;
        try {
            expression(e->args[0]);
        } catch (...) {
            allow_async_let_await = saved_allow_al;
            throw;
        }
        allow_async_let_await = saved_allow_al;
        const Type op = e->args[0]->type;
        resolve_operation(op, e->span, e->args[0]->span, "await", e->type, e->link_name,
                          e->instance_call);
        if (e->args[0]->kind == Expr::Name && async_let_polls.contains(e->args[0]->symbol)) {
            auto move = make_expr();
            move->kind = Expr::Move;
            move->text = "move";
            move->span = e->args[0]->span;
            move->args.push_back(std::move(e->args[0]));
            check_move(*move);
            e->args[0] = std::move(move);
        }
    }
    bool user_operand(const Type& t) const {
        // D780: the StringView lang item keeps its built-in text operators (`+` fold, slicing).
        // A scalar name is reserved (E0101), so it skips the two program-wide map lookups (P2 a2:
        // every `i32 + i32` paid them, a cache-missing walk that grows with the program).
        return t.form == Type::Named && !t.bits() && !t.string_view() &&
               (program.structures->contains(t.name) || program.enumerations->contains(t.name));
    }
    // A Binary / Unary whose left (only) operand is a user struct / enum becomes a call of its
    // std::ops conformance method (`a * b` -> `Vec3.Mul<f32>.mul(a, b)`): the left type selects
    // the conformances, the right operand's type picks among them. Returns false when the
    // operator stays built in. `!=` = `!a.eq(&b)`.
    // Search visible statement methods even when a private implementation was
    // rejected before registration, so the call retains its E0111 diagnostic.
    // Compare the resolved interface, including aliases and re-exports.
    std::vector<Function*> statement_operator_methods(const Type& left, const Interface* interface,
                                                      std::string_view method, const E& operand,
                                                      Span span) {
        if (!interface) {
            return {};
        }
        const bool floating = IsFloatingLiteral(operand);
        const bool integral = !floating && operand->kind == Expr::Integer &&
                              operand->literal == Expr::Literal::Number;
        const auto& homes = reexport_homes();
        std::vector<Function*> found;
        const auto* ci = program.check_index ? program.check_index->BodyDeclarations() : nullptr;
        for (auto* home : homes) {
            auto visit_fn = [&](Function& g) {
                // An untyped literal left operand (`2.0 * v`) takes any scalar of its kind.
                const bool fits = g.method_type && (*g.method_type == left ||
                                                    (floating && g.method_type->floating()) ||
                                                    (integral && g.method_type->integer()));
                if (!g.conformance_statement || !fits || g.parameters.size() != 2) {
                    return;
                }
                auto* owner = FindDeclaringUnit(program, *home);
                const auto implements = [&](size_t index) {
                    if (!owner || index >= home->statement_records.size()) {
                        return false;
                    }
                    const auto& written = home->statement_records[index].interface_type;
                    return FindWrittenInterface(program, *owner, written) == interface;
                };
                if ((implements(*g.conformance_statement) ||
                     std::ranges::any_of(g.also_implements, implements)) &&
                    std::ranges::find(found, &g) == found.end()) {
                    // As impl_method: a private statement method of another module is E0111,
                    // a poisoned one silences the call (D201).
                    if (home != &module && !g.public_symbol) {
                        s.fail("E0111",
                               "method '" + g.name + "' is private to module " + home->name, span);
                    }
                    note_import_use(home);
                    found.push_back(usable(&g));
                }
            };
            if (ci) {
                for (Function* g : ci->ImplementationsNamed(home, method)) {
                    if (DeclarationIndex::IsDeclaredFunction(*home, g)) {
                        visit_fn(*g);
                    }
                }
            } else {
                for (auto& g : home->functions) {
                    if (g.conformance_statement &&
                        std::string_view(g.name).substr(g.name.rfind('.') + 1) == method) {
                        visit_fn(g);
                    }
                }
            }
        }
        return found;
    }
    // L-6: element enums already given their one Flags<E> E0102.
    std::unordered_set<const Enumeration*> flag_enums_reported;
    // L-6 (D1045): the element enum `E` of an expected `std::flags::Flags<E>`, else null.
    const Type* flags_element(const Type& type) const {
        if (type.form != Type::Named) {
            return nullptr;
        }
        const auto found = program.structures->find(type.name);
        if (found == program.structures->end()) {
            return nullptr;
        }
        const Structure& structure = *found->second;
        if (!program.is_lang_item(LangItem::Flags, &structure) ||
            structure.instance_args.size() != 1) {
            return nullptr;
        }
        return &structure.instance_args[0];
    }
    // L-6 (D1045, D1046): where a `Flags<E>` is expected, the variant literal `.v` / `E.v` of
    // a fieldless enum `E` is the one-bit set `{ bits: 1 << index }` (index = declaration
    // order, at most 32 variants). The node becomes that initializer; false = not a flags use.
    bool flag_literal(E& e, const Type& expected) {
        const Type* element = flags_element(expected);
        if (!element) {
            return false;
        }
        const auto variant = variant_named(e->text, e->span, *element, e.get());
        if (!variant || variant->first->type != *element) {
            return false; // not a variant of E: the ordinary path reports it
        }
        const Enumeration& enumeration = *variant->first;
        // A bad element enum is reported once per enum (not per literal x variant); the
        // literal then becomes the empty set so no shift by >= 64 is ever computed.
        const auto payload = std::ranges::find_if(enumeration.variants,
                                                  [](const auto& v) { return !v.fields.empty(); });
        const bool backed = enumeration.has_backing_int();
        const bool too_many = enumeration.variants.size() > 32;
        const bool bad = backed || payload != enumeration.variants.end() || too_many;
        if (bad && flag_enums_reported.insert(&enumeration).second) {
            if (backed) {
                s.fail("E0102",
                       "Flags<" + display_type(*element) +
                           "> requires an unbacked fieldless enum; '" + enumeration.name +
                           "' has explicit backing type '" + display_type(*enumeration.repr_type) +
                           "'",
                       e->span);
            } else if (payload != enumeration.variants.end()) {
                s.fail("E0102",
                       "Flags<" + display_type(*element) + "> needs a fieldless enum; variant '" +
                           payload->name + "' has a payload",
                       e->span);
            } else {
                s.fail("E0102",
                       "Flags<" + display_type(*element) + "> holds at most 32 variants; " +
                           display_type(*element) + " has " +
                           std::to_string(enumeration.variants.size()),
                       e->span);
            }
        }
        links_.IndexVariant(e->text, e->span, enumeration, variant->second);
        auto bits = make_expr();
        bits->kind = Expr::Integer;
        bits->literal = Expr::Literal::Number;
        bits->text = bad ? "0" : std::to_string(uint64_t{1} << variant->second);
        bits->span = e->span;
        e->kind = Expr::Initializer;
        e->text.clear();
        e->field_names = {"bits"};
        e->field_indices.clear();
        e->args.clear();
        e->args.push_back(std::move(bits));
        expression(e, expected);
        return true;
    }
    static std::optional<std::pair<LangItem, std::string_view>>
    operator_interface_method(std::string_view op, bool is_unary, bool allow_comparison) {
        if (is_unary) {
            if (op == "-") {
                return std::pair<LangItem, std::string_view>{LangItem::Neg, "neg"};
            }
            if (op == "~") {
                return std::pair<LangItem, std::string_view>{LangItem::BitNot, "bitnot"};
            }
            return std::nullopt;
        }
        static constexpr std::array<
            std::pair<std::string_view, std::pair<LangItem, std::string_view>>, 16>
            table{{{"+", {LangItem::Add, "add"}},
                   {"-", {LangItem::Sub, "sub"}},
                   {"*", {LangItem::Mul, "mul"}},
                   {"/", {LangItem::Div, "div"}},
                   {"%", {LangItem::Rem, "rem"}},
                   {"&", {LangItem::BitAnd, "bitand"}},
                   {"|", {LangItem::BitOr, "bitor"}},
                   {"^", {LangItem::BitXor, "bitxor"}},
                   {"<<", {LangItem::Shl, "shl"}},
                   {">>", {LangItem::Shr, "shr"}},
                   {"==", {LangItem::Eq, "eq"}},
                   {"!=", {LangItem::Eq, "eq"}},
                   {"<", {LangItem::Order, "compare"}},
                   {"<=", {LangItem::Order, "compare"}},
                   {">", {LangItem::Order, "compare"}},
                   {">=", {LangItem::Order, "compare"}}}};
        const size_t limit = allow_comparison ? table.size() : 10;
        for (size_t i = 0; i < limit; ++i) {
            if (table[i].first == op) {
                return table[i].second;
            }
        }
        return std::nullopt;
    }
    bool operator_call(E& e, ExpectedType expected) {
        const bool is_unary = e->kind == Expr::Unary;
        // L-6 (D1045): `.a | .b` (or `E.a | E.b`) where a `Flags<E>` is expected: the left
        // variant literal is a one-bit set, so the operator is the set's (no hint: `.a` alone
        // has no type).
        const Type* flag_element = !is_unary && expected ? flags_element(*expected) : nullptr;
        bool flag_left =
            flag_element && e->args[0]->kind == Expr::Variant && e->args[0]->args.empty();
        auto left = flag_left ? std::optional<Type>(*expected) : hint(e->args[0]);
        if (flag_element && left && *left == *flag_element) {
            flag_left = true; // `E.a | ..`: checked as the one-bit set too
            left = *expected;
        }
        // RF2.d.6 (Rhift F-031): `.a | .b | .c` = `(.a | .b) | .c`; the untyped left chain
        // checks as the expected set too (its own left variant then does).
        if (flag_element && !left && e->args[0]->kind == Expr::Binary) {
            flag_left = true;
            left = *expected;
        }
        // A borrowed operand (`a: &V`, `a == b`) selects the conformances of the pointee;
        // `receiver` re-borrows / copies it out of the reference.
        while (left && left->reference()) {
            left = *left->element;
        }
        // H3.1c (D706): a `distinct D: T` keeps its built-in `==` / `!=` (and refusal of every
        // other operator) through `distinct_compare`; it never dispatches to std::ops.
        // c7 slice 3: a type parameter (`a + b`, a: T) dispatches through its bounds; the
        // instance turns a scalar receiver back into the built-in operator (instances.cpp).
        const bool parameter = left && left->form == Type::Parameter;
        // c7 slice 3: a scalar left operand with a user-type right one (`2.0 * v`) dispatches to
        // the scalar's statement conformance `f32 impl ops::Mul<V>;` (D735).
        if (!left && !is_unary &&
            (IsFloatingLiteral(e->args[0]) ||
             (e->args[0]->kind == Expr::Integer && e->args[0]->literal == Expr::Literal::Number))) {
            left = Type{IsFloatingLiteral(e->args[0]) ? "f64" : "i32"}; // an untyped literal
        }
        const std::string_view text = e->text;
        const bool comparison = text == "==" || text == "!=" || text == "<" || text == "<=" ||
                                text == ">" || text == ">="; // Eq / Order take no Rhs
        const bool scalar_left =
            !is_unary && !comparison && left && !parameter && left->form == Type::Named &&
            (left->numeric() || left->name == "bool" || left->character()) && [&] {
                auto right = hint(e->args[1]);
                while (right && right->reference()) {
                    right = *right->element;
                }
                return right && user_operand(*right) && !DistinctStructure(program, *right);
            }();
        const bool sv_eq = !is_unary && (text == "==" || text == "!=") && left &&
                           left->string_view() && program.lang_interface(LangItem::Eq) != nullptr;
        if (!left || (!parameter && !scalar_left && !sv_eq && !user_operand(*left)) ||
            DistinctStructure(program, *left) ||
            ((text == "==" || text == "!=") && BackedEnumeration(program, *left))) {
            return false;
        }
        const std::string op = e->text;
        const auto entry = operator_interface_method(op, is_unary, true);
        if (!entry) {
            s.fail("E0102",
                   "operator '" + op + "' cannot be overloaded (spec 11 Operators); " +
                       display_type(*left) + " has no built-in '" + op + "'",
                   e->span);
        }
        const auto [role, method] = *entry;
        const auto interface_name = lang_item_spec(role).name();
        const Interface* interface = program.lang_interface(role);
        const auto key = ConformanceKey(program, *left);
        std::vector<Function*> candidates;
        if (parameter) {
            if (interface && SatisfiesInterface(program, *left, interface)) {
                candidates.push_back(bound_method(*left, std::string(method), e->span));
            }
        } else if (scalar_left) {
            candidates = statement_operator_methods(*left, interface, method, e->args[0], e->span);
        } else if (interface) {
            const bool conditional = program.conformance_conditions.contains({interface, key});
            bool excluded = false;
            for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
                 it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == key;
                 ++it) {
                if (std::get<3>(it->first) == method) {
                    if (conditional &&
                        !SatisfiesInterface(program, *left, interface, &std::get<2>(it->first))) {
                        excluded = true;
                        continue;
                    }
                    candidates.push_back(it->second.first);
                }
            }
            // R5c.1 slice 3 (D-C294): a conditional conformance answers only the instances
            // meeting its head.
            if (excluded && candidates.empty()) {
                std::string message = "operator '";
                message += op;
                message += "' needs ";
                message += display_type(*left);
                message += " to implement ops::";
                message += interface_name;
                message += "; its conformance holds only when the type arguments meet its bounds";
                s.fail("E0414", message, e->span);
            }
        }
        const std::string what = "ops::" + std::string(interface_name);
        if (candidates.empty()) {
            s.fail("E0102",
                   "operator '" + op + "' needs " + display_type(*left) + " to implement " + what +
                       " (spec 11 Operators)",
                   e->span);
        }
        // Spec 11: concrete comparisons also require equality with Self (D732).
        const bool ordering = role == LangItem::Order;
        if (const Interface* eq = program.lang_interface(LangItem::Eq);
            ordering && eq && !SatisfiesBound(program, *left, eq, {})) {
            s.fail("E0102",
                   display_type(*left) + " implements ops::Order but not ops::Eq; Order requires Eq"
                                         " (spec 11 Operators)",
                   e->span);
        }
        Function* chosen = candidates.size() == 1 ? candidates[0] : nullptr;
        if (!chosen) {
            // Several `Mul<A>` conformances: the right operand's type picks one; an untyped
            // literal picks the only integer / floating right operand type.
            auto right = hint(e->args[1]);
            while (right && right->reference()) {
                right = *right->element;
            }
            const bool floating = IsFloatingLiteral(e->args[1]);
            const bool integral = !floating && e->args[1]->kind == Expr::Integer &&
                                  e->args[1]->literal == Expr::Literal::Number;
            for (auto* f : candidates) {
                const Type& param = f->parameters[1].type;
                Type want = param.reference() ? *param.element : param;
                if (role == LangItem::Eq && TypeMentionsParameter(want)) {
                    if (const auto* args = instance_parts(*left).second) {
                        want = substitute_type_params(program, f->generics, *args, want);
                    }
                }
                const bool fits = right      ? *right == want
                                  : floating ? want.floating()
                                  : integral ? want.integer()
                                             : false;
                if (fits) {
                    if (chosen) {
                        std::string message = "operator '" + op;
                        message += "': the right operand fits several ";
                        message += what;
                        message += " conformances of ";
                        message += display_type(*left);
                        message += "; give it a type";
                        s.fail("E0102", message, e->args[1]->span);
                    }
                    chosen = f;
                }
            }
            if (!chosen) {
                s.fail("E0102",
                       "operator '" + op + "': no " + what + " conformance of " +
                           display_type(*left) + " takes this right operand" +
                           (right ? " (" + display_type(*right) + ")" : std::string()),
                       e->args[1]->span);
            }
        }
        if (e->args[0]->kind == Expr::PlaceValue && !left->copyable()) {
            s.fail("E0102",
                   "compound assignment '" + op + "=' needs a copyable " + display_type(*left) +
                       " (spec 11 Operators); write `a = a " + op + " b`",
                   e->span);
        }
        auto call = make_expr();
        call->kind = Expr::MethodCall;
        call->text = std::string(method);
        call->span = e->span;
        call->args = std::move(e->args);
        operator_methods[call.get()] = chosen;
        if (flag_left) {
            flag_receivers[call.get()] = *left;
        }
        invalidate_hint(e.get());
        if (op == "!=") {
            e->args.clear();
            e->kind = Expr::Unary;
            e->text = "!";
            e->args.push_back(std::move(call));
        } else if (ordering) {
            // `a < b` = `a.compare(&b).is_lt()` (std::ops Ordering methods).
            e->args.clear();
            e->kind = Expr::MethodCall;
            e->text = op == "<" ? "is_lt" : op == "<=" ? "is_le" : op == ">" ? "is_gt" : "is_ge";
            e->args.push_back(std::move(call));
        } else {
            e = std::move(call);
        }
        expression_value(e, expected);
        return true;
    }
    // c7 slice 4 (D736, spec 11 Operators): `a[i]` on a user type (or a type parameter bounded
    // by ops::Index) is the place `*a.index(i)`, a shared borrow of `a`. A mutable use
    // (assignment, compound assignment, `&mut`, a `&mut self` receiver) switches the node to
    // `*a.index_mut(i)` through `mutable_index`. The value is the IndexMut function or null.
    std::unordered_map<const Expr*, Function*> index_places;
    Function* index_method(const Type& base, LangItem role, std::string_view method,
                           const E& index) {
        const Interface* interface = program.lang_interface(role);
        if (!interface) {
            return nullptr;
        }
        std::vector<Function*> candidates;
        if (base.form == Type::Parameter) {
            if (SatisfiesInterface(program, base, interface)) {
                candidates.push_back(bound_method(base, std::string(method), index->span));
            }
        } else {
            const auto key = ConformanceKey(program, base);
            for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
                 it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == key;
                 ++it) {
                if (std::get<3>(it->first) == method) {
                    candidates.push_back(it->second.first);
                }
            }
        }
        if (candidates.size() <= 1) {
            return candidates.empty() ? nullptr : candidates[0];
        }
        // `Index<usize>` + `Index<Key>`: the index operand's type picks; an untyped integer
        // literal picks `usize` (else the only integer Idx).
        auto given = hint(index);
        // `-1` is a unary minus over a literal: still a literal, and only a signed Idx takes it.
        const Expr* operand = index.get();
        const bool negated =
            operand->kind == Expr::Unary && operand->text == "-" && operand->args.size() == 1;
        if (negated) {
            operand = operand->args[0].get();
        }
        const bool literal =
            !given && operand->kind == Expr::Integer && operand->literal == Expr::Literal::Number;
        Function* chosen = nullptr;
        Function* widened = nullptr;
        Function* integral = nullptr;
        for (auto* f : candidates) {
            const Type& want = f->parameters[1].type;
            if (given && *given == want) {
                chosen = f;
            }
            if (given && !widened && index_widens(*given, want)) {
                widened = f;
            }
            if (literal && want.integer() && (!negated || want.signed_int())) {
                if (want.name == (negated ? "isize" : "usize")) {
                    chosen = f;
                }
                integral = integral ? integral : f;
            }
        }
        if (!chosen && widened) {
            chosen = widened;
        }
        if (!chosen && literal) {
            chosen = integral;
        }
        if (!chosen) {
            s.fail("E0102",
                   "indexing: no ops::" + interface->name + " conformance of " +
                       display_type(base) + " takes this index" +
                       (given ? " (" + display_type(*given) + ")" : std::string()),
                   index->span);
        }
        return chosen;
    }
    bool index_operator(E& e, const std::optional<Type>& expected) {
        auto base = hint(e->args[0]);
        if (!base && e->args[0]->kind != Expr::ArrayLiteral &&
            e->args[0]->kind != Expr::ArrayRepeat && e->args[0]->kind != Expr::Null) {
            {
                const bool prev_unsized = allow_unsized;
                allow_unsized = true;
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
                allow_unsized = prev_unsized;
            }
            e->args[0]->prechecked = true;
            base = e->args[0]->type;
        }
        Function* read = nullptr;
        for (size_t deref_steps = 0;; ++deref_steps) {
            while (base && (base->reference() || base->form == Type::Owner)) {
                base = *base->element;
            }
            if (!base || (base->form != Type::Parameter &&
                          (!user_operand(*base) || DistinctStructure(program, *base)))) {
                return false;
            }
            read = index_method(*base, LangItem::Index, "index", e->args[1]);
            if (read) {
                break;
            }
            if (deref_steps >= max_deref_steps ||
                !lookup_deref_fn(*base, LangItem::Deref, "deref", e->span)) {
                s.fail("E0102",
                       "indexing needs " + display_type(*base) +
                           " to implement ops::Index (spec 11 Operators)",
                       e->span);
            }
            if (!e->args[0]->prechecked) {
                {
                    const bool prev_unsized = allow_unsized;
                    allow_unsized = true;
                    PlaceMark operand{place_operands, e->args[0].get()};
                    expression(e->args[0]);
                    allow_unsized = prev_unsized;
                }
                e->args[0]->prechecked = true;
            }
            if (!try_deref_step(e->args[0], e->span)) {
                return false;
            }
            e->args[0]->prechecked = true;
            base = e->args[0]->type;
        }
        Function* write = index_method(*base, LangItem::IndexMut, "index_mut", e->args[1]);
        if (write && base->form != Type::Parameter && read->result.element &&
            write->result.element && *read->result.element != *write->result.element) {
            s.fail("E0102",
                   display_type(*base) + ": the ops::IndexMut Output must be the ops::Index one",
                   e->span);
        }
        auto call = make_expr();
        call->kind = Expr::MethodCall;
        call->text = "index";
        call->span = e->span;
        call->args = std::move(e->args);
        if (read->parameters.size() == 2 && read->parameters[1].type == Type{"usize"}) {
            check_index_operand(call->args[1]);
            call->args[1]->prechecked = true;
        }
        operator_methods[call.get()] = read;
        // The Index node itself becomes the Dereference, so place marks on it stay valid.
        e->args.clear();
        e->kind = Expr::Dereference;
        e->args.push_back(std::move(call));
        index_places[e.get()] = write;
        expression_value(e, expected);
        return true;
    }
    // A mutable use of `place` (assignment target, `&mut`, `&mut self` receiver): switch the
    // `*a.index(i)` it projects from (field / built-in element of it) to `*a.index_mut(i)`.
    // False when there is none or the base is not mutable (the caller reports E0104).
    bool mutable_index(Expr& place) {
        if ((place.kind == Expr::Member || place.kind == Expr::Index) && !place.args.empty() &&
            place.args[0] && !place.args[0]->type.reference()) {
            if (!mutable_index(*place.args[0])) {
                return false;
            }
            place.mutable_place = place.args[0]->mutable_place;
            return true;
        }
        const auto found = index_places.find(&place);
        if (found == index_places.end() || place.mutable_place || place.args.empty()) {
            return false;
        }
        Function* write = found->second;
        Expr& call = *place.args[0];
        const bool is_deref = call.text == "deref";
        if (!write) {
            auto base = call.args.empty() ? Type{} : call.args[0]->type;
            while (base.reference()) {
                base = *base.element;
            }
            s.fail("E0104",
                   is_deref ? ("this dereference needs mutable access: " + display_type(base) +
                               " implements read-only deref without mutable deref")
                            : ("this `a[i]` needs mutable access: " + display_type(base) +
                               " implements ops::Index but not ops::IndexMut (spec 11 Operators)"),
                   place.span);
        }
        if (call.args.empty() || call.args[0]->kind != Expr::Borrow || call.args[0]->args.empty()) {
            return false;
        }
        Expr& borrow = *call.args[0];
        Expr& base = *borrow.args[0];
        if (!base.mutable_place && !mutable_index(base)) {
            return false;
        }
        if (!base.mutable_place) {
            return false;
        }
        borrow.text = "&mut";
        borrow.type = Type::compose(Type::MutableReference, *borrow.type.element);
        call.text = is_deref ? "deref_mut" : "index_mut";
        call.operands_first = true;
        call.link_name = write->link_name;
        // HX1.4 (L324): conformance (E0413) gives index_mut exactly the owner's generics, so a
        // count unlike index's is a checker bug: raise it instead of linking the generic body.
        if (call.instance_call && write->generics.size() != call.instance_call->args.size()) {
            throw std::logic_error("internal error: index_mut type parameters differ from index");
        }
        if (call.instance_call) {
            // A generic owner (`ArrayList<T>`): index_mut binds the same owner args as index.
            auto instance = std::make_shared<InstanceCall>(*call.instance_call);
            instance->generic = write;
            bool concrete = true;
            for (const auto& argument : instance->args) {
                concrete = concrete && !NeedsSubstitution(argument);
            }
            if (concrete) {
                call.link_name = instance_link_name(write->link_name, instance->args);
            }
            call.instance_call = std::move(instance);
            {
                const EffectCaptureScope fx_scope(program);
                if (auto effect = fx_scope.Recorder()) {
                    effect->FunctionArgs(SummaryEffect::kWriteInstance, *write, call.instance_call->args, concrete);
                }
            }
        }
        call.bound_interface = write->bound_interface;
        call.bound_arguments = write->bound_arguments;
        call.borrow_source = write->borrow_source;
        call.borrow_field = write->borrow_field;
        call.borrow_carried = write->borrow_carried;
        call.borrow_sources_more = write->borrow_sources_more;
        call.type = Type::compose(Type::MutableReference, *call.type.element);
        operator_methods[&call] = write;
        place.mutable_place = true;
        links_.RefreshDerefNotes(&call);
        return true;
    }

    static constexpr size_t max_deref_steps = 8;
    Function* lookup_deref_fn(const Type& base, LangItem role, std::string_view method, Span span,
                              bool fail_ambiguous = true) {
        const Interface* interface = program.lang_interface(role);
        if (!interface) {
            return nullptr;
        }
        std::vector<Function*> candidates;
        if (base.form == Type::Parameter) {
            if (SatisfiesInterface(program, base, interface)) {
                candidates.push_back(bound_method(base, std::string(method), span, nullptr, false));
            }
        } else {
            const auto key = ConformanceKey(program, base);
            for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
                 it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == key;
                 ++it) {
                if (std::get<3>(it->first) == method && it->second.first) {
                    candidates.push_back(it->second.first);
                }
            }
        }
        if (candidates.size() > 1) {
            if (!fail_ambiguous) {
                return nullptr;
            }
            s.fail("E0416",
                   "ambiguous " + interface->name + " conformance on " + display_type(base), span);
        }
        return candidates.empty() ? nullptr : candidates[0];
    }

    bool try_raw_pointer_deref_step(E& expr, Span span, const std::string& context) {
        while (expr->type.reference() && expr->type.element && expr->type.element->pointer()) {
            dereference_one(expr);
        }
        if (!expr->type.pointer() || !expr->type.element) {
            return false;
        }
        if (expr->type.element->form == Type::Named && expr->type.element->name == "void") {
            return false;
        }
        if (unsafe_depth == 0) {
            diagnostic_rules::require_unsafe(
                s,
                "dereferencing a raw pointer for " + context +
                    " requires an `unsafe { }` block (the pointer must be valid, aligned and "
                    "point to a live value)",
                span);
        }
        if (const auto opaque = program.structures->find(expr->type.element->name);
            expr->type.element->form == Type::Named && opaque != program.structures->end() &&
            opaque->second->c_opaque) {
            s.fail("E0607",
                   "dereferencing needs a sized pointee; c opaque type '" + opaque->second->name +
                       "' has no size or value",
                   span);
        }
        auto deref = make_expr();
        deref->kind = Expr::Dereference;
        deref->span = expr->span;
        deref->type = *expr->type.element;
        deref->is_place = true;
        deref->mutable_place = (expr->type.form == Type::Pointer);
        deref->args.push_back(std::move(expr));
        expr = std::move(deref);
        return true;
    }

    bool try_deref_step(E& receiver_expr, Span span) {
        Type base = receiver_expr->type;
        while (base.reference() || base.form == Type::Owner) {
            base = *base.element;
        }
        Function* read = lookup_deref_fn(base, LangItem::Deref, "deref", span);
        if (!read) {
            return false;
        }
        Function* write = lookup_deref_fn(base, LangItem::DerefMut, "deref_mut", span);
        auto call = make_expr();
        call->kind = Expr::MethodCall;
        call->text = "deref";
        call->span = receiver_expr->span;
        call->args.push_back(std::move(receiver_expr));
        operator_methods[call.get()] = read;
        links_.RecordSyntheticCall(call.get());
        expression(call);
        if (!call->type.reference() || !call->type.element) {
            s.fail("E0102", "deref method must return a reference", span);
        }
        if (write) {
            std::optional<Type> write_result;
            if (write->generics.empty()) {
                write_result = write->result;
            } else {
                write_result = method_hint(write, base);
            }
            const bool mismatched_generics =
                call->instance_call && write->generics.size() != call->instance_call->args.size();
            if (mismatched_generics ||
                (base.form != Type::Parameter &&
                 (!write_result || write_result->form != Type::MutableReference ||
                  !write_result->element || *write_result->element != *call->type.element))) {
                s.fail("E0102",
                       display_type(base) +
                           ": the ops::DerefMut Target must match ops::Deref Target",
                       span);
            }
        }
        const Expr* call_ptr = call.get();
        auto deref = make_expr();
        deref->kind = Expr::Dereference;
        deref->span = call->span;
        deref->type = *call->type.element;
        deref->is_place = true;
        deref->mutable_place = false;
        deref->args.push_back(std::move(call));
        index_places[deref.get()] = write;
        links_.RecordDeref(*deref, call_ptr, base);
        receiver_expr = std::move(deref);
        return true;
    }

    // Whether `place` projects from a `*a.index_mut(i)` (c7 slice 4): the write evaluates its
    // right side first (Stmt::value_first).
    static bool through_index_mut(const Expr* place) {
        while (place && !place->args.empty()) {
            if (place->kind == Expr::Dereference && place->args[0]->kind == Expr::Call &&
                place->args[0]->operands_first) {
                return true;
            }
            if (place->kind != Expr::Member && place->kind != Expr::Index &&
                place->kind != Expr::Dereference) {
                return false;
            }
            place = place->args[0].get();
        }
        return false;
    }
    // RF2.d.3 (F-037, D1070): a call to a generic fn whose result is a bare type parameter
    // (`memory::replace<T>(..): T`) checks against the whole expected optional: `T` may be the
    // optional itself (`replace(&mut s.item, null)` on a `Token?` field), so peeling `T?` to `T`
    // first would bind `T` to the payload and clash with the arguments.
    bool returns_bare_parameter(const E& e) {
        if (e->kind != Expr::Call || e->type_args || e->text.empty() || scopes.HasLocalRoot(e->text)) {
            return false;
        }
        const auto fn_it = functions.find(e->text);
        const auto* f = fn_it != functions.end() ? fn_it->second : nullptr;
        if (!f && e->text.find('.') != std::string::npos) {
            f = find_function(e->text, e->span);
        }
        if (!f || f->generics.empty() || f->result.form != Type::Parameter ||
            !parameter_index(*f, f->result)) {
            return false;
        }
        // Only when an argument already says `T` is an optional (`&mut s.item` with an optional
        // field); `replace(&mut map_value, move v)` with expected `V?` still wraps the `V`.
        for (size_t i = 0; i < f->parameters.size() && i < e->args.size(); ++i) {
            const auto& p = f->parameters[i].type;
            const bool direct = p.form == Type::Parameter && p.name == f->result.name;
            const bool through = p.reference() && p.element && p.element->form == Type::Parameter &&
                                 p.element->name == f->result.name;
            if (!direct && !through) {
                continue;
            }
            auto argument = hint(e->args[i]);
            if (argument && through && argument->reference() && argument->element) {
                argument = *argument->element;
            } else if (through) {
                argument.reset();
            }
            if (argument) {
                return argument->form == Type::Optional;
            }
        }
        return false;
    }
    std::optional<Type> deref_step_hint(Type cur, Span span) {
        while (cur.reference() || cur.form == Type::Owner) {
            if (!cur.element) {
                return {};
            }
            cur = *cur.element;
        }
        Function* read = lookup_deref_fn(cur, LangItem::Deref, "deref", span, false);
        if (!read) {
            return {};
        }
        auto res = method_hint(read, cur);
        if (!res || !res->reference() || !res->element) {
            return {};
        }
        return *res->element;
    }
    std::optional<Type> method_call_hint(Type cur, const std::string& method,
                                         const TypeArguments* type_args, Span span) {
        for (size_t step = 0;; ++step) {
            if (cur.pointer() && pointer_method_info(method)) {
                return pointer_method_type(cur, method, type_args);
            }
            if (auto builtin = array_method(cur, method)) {
                return builtin;
            }
            if (auto atomic = atomic_method_type(cur, method, span)) {
                return atomic;
            }
            if (IsIntegerReceiver(cur)) {
                if (const auto* bits = FindIntegerMethod(method)) {
                    return bits->ResultType(cur);
                }
            }
            if (const auto* math = FindFloatMethod(cur, method)) {
                return float_method_type(cur, *math);
            }
            if (const auto* lanes = FindSimdMethod(cur, method)) {
                return lanes->ResultType(cur);
            }
            if (method == "eq") {
                Type base = cur;
                while (base.reference() && base.element) {
                    base = *base.element;
                }
                if (BackedEnumeration(program, base) && !enum_method(base, "eq", span) &&
                    !impl_method(base, "eq", span, true)) {
                    return Type{"bool"};
                }
            }
            const Field* callee = nullptr;
            if (auto f = method_or_field(cur, method, span, &callee, false)) {
                return method_hint(f, cur, type_args);
            }
            if (callee) {
                return *callee->type.element; // D-CI3-2: a call through a fn-pointer field
            }
            if (step >= max_deref_steps) {
                break;
            }
            auto next = deref_step_hint(cur, span);
            if (!next) {
                break;
            }
            cur = *next;
        }
        return {};
    }
    std::optional<Type> member_field_hint(Type cur, const std::string& name, Span span) {
        for (size_t step = 0;; ++step) {
            while (cur.reference() || cur.form == Type::Owner) {
                cur = *cur.element;
            }
            // A generic call's hint keeps its unsubstituted result (`&T`): the field is
            // known only once the call is checked, so no hint here.
            if (cur.form == Type::Parameter) {
                return {};
            }
            if (const auto [member, _] = field(cur, name, span, false); member) {
                return member->type;
            }
            if (step >= max_deref_steps) {
                break;
            }
            auto next = deref_step_hint(cur, span);
            if (!next) {
                break;
            }
            cur = *next;
        }
        return {};
    }
    std::optional<Type> hint(const E& e) {
        const size_t idx = infer_hint ? 1 : 0;
        if (const auto hit = hint_cache[idx].find(e.get()); hit != hint_cache[idx].end()) {
            return hit->second;
        }
        auto out = hint_uncached(e);
        hint_cache[idx].insert_or_assign(e.get(), out);
        return out;
    }
    std::optional<Type> hint_uncached(const E& e) {
        const DeprecatedSuppressGuard dep_guard(true);
        validate_qualification(e);
        if (e->kind == Expr::Try) {
            if (e->args[0]->kind == Expr::New) {
                return hint(e->args[0]); // `try new T {..}`: the owner (RF1.l)
            }
            auto inner = hint(e->args[0]);
            return inner && inner->form == Type::Result ? std::optional<Type>{*inner->element}
                                                        : std::optional<Type>{};
        }
        if (e->kind == Expr::Initializer && e->text == "$tuple") {
            return {};
        }
        if ((e->kind == Expr::Name || e->kind == Expr::Initializer || e->kind == Expr::Variant) &&
            !e->text.starts_with('.')) {
            const auto dot = e->text.find_last_of('.');
            Module* owner = nullptr;
            const bool bare_generic =
                dot != std::string::npos && dot != 0 && !(e->type_args && e->type_args_on_type) &&
                FindTemplate(program, unit, e->text.substr(0, dot), &owner).second;
            if (bare_generic) {
                return {}; // the instance comes from the expected type
            }
            if (e->kind == Expr::Name && dot != std::string::npos &&
                c_enum_member(e->text, {}).first) {
                return ResolveType(program, unit, Type{e->text.substr(0, dot)}, e->span);
            }
            if (auto variant = variant_named(e->text, e->span, {}, e.get())) {
                return variant->first->type;
            }
        }
        if (e->kind == Expr::New) {
            // HX1.4: `new fn [..]` has no written type to read; its owner forms when checked.
            if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
                return std::nullopt;
            }
            auto value = literal_type(*e->args[0], {});
            return Type::compose(Type::Owner, std::move(value));
        }
        if (e->kind == Expr::PlaceValue || e->kind == Expr::Temporary) {
            return e->type;
        }
        if (e->kind == Expr::Move) {
            return hint(e->args[0]);
        }
        if (e->kind == Expr::Borrow || e->kind == Expr::Dereference) {
            auto inner = hint(e->args[0]);
            if (!inner) {
                return {};
            }
            if (e->kind == Expr::Borrow) {
                return Type::compose(
                    e->text == "&mut" ? Type::MutableReference : Type::SharedReference, *inner);
            }
            return inner->reference() || inner->pointer() || inner->form == Type::Owner
                       ? std::optional<Type>{*inner->element}
                       : std::optional<Type>{};
        }
        if (e->kind == Expr::Boolean) {
            return Type{"bool"};
        }
        if (const auto selected = vendor_row(*e)) {
            return vendor_type(selected->owner, selected->row.result, e->span);
        }
        if (const auto* row = fast_math_role(*e)) {
            Type t = fast_math_type(e); // H7.8 `fast::sin(v).reduce_add()`
            if (row->name == "sin_cos") {
                return program.navigating ? Type::tuple({t, t})
                                          : MakeTuple(program, &unit, {t, t}, e->span);
            }
            return t;
        }
        if (char_from_u32(*e)) {
            return Type::compose(Type::Optional, Type{"char"});
        }
        if (auto found = int_static(*e)) {
            return found->first;
        }
        if (auto found = simd_static(*e)) {
            return found->first;
        }
        if (auto converted = distinct_conversion_type(*e)) {
            return converted;
        }
        if (e->kind == Expr::Call) {
            // H2.3a: layout queries are usize, so `size_of<S>() == 24` types the literal.
            if (const auto query = memory_intrinsic_name(e->text);
                query && (*query == "size_of" || *query == "align_of" || *query == "offset_of")) {
                return Type{"usize"};
            } else if (query && *query == "type_name") {
                return StringViewType(program, s, e->span);
            } else if (query && *query == "type_id") {
                return LangItemType(program, LangItem::TypeId, s, e->span);
            } else if (query && *query == "black_box") {
                if (e->type_args && e->type_args->size() == 1 && !(*e->type_args)[0].value) {
                    return ResolveLocalType(program, unit, scopes, (*e->type_args)[0].type, (*e->type_args)[0].span);
                }
                if (!e->args.empty()) {
                    return hint(e->args[0]);
                }
            }
        }
        if (retype_primitive(*e)) {
            return StringViewType(program, s, e->span);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
            return StringViewType(program, s, e->span);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::Bytes) {
            return embed_bytes_type();
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::DirEntries) {
            return embed_dir_type(program, unit, e->span);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::CText) {
            return LangItemType(program, LangItem::CStr, s, e->span);
        }
        if (e->kind == Expr::Integer && e->literal == Expr::Literal::WText) {
            return LangItemType(program, LangItem::WStr, s, e->span);
        }
        if (e->kind == Expr::Integer && e->literal != Expr::Literal::Number) {
            return Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
        }
        if (e->kind == Expr::Name) {
            if (e->dyn_slot == Expr::fn_pointer_slot) {
                return e->type;
            }
            // D747: a capturing literal's type is its env ref struct, made when it is checked.
            if (capturing_closure(e->text, e->span)) {
                return std::nullopt;
            }
            if (associated_constant(*e, false)) {
                return e->type;
            }
            if (auto* named = named_function_value(e->text, e->span)) {
                refuse_builtin_reference(*named, e->span);
                if (ClosureNeedsInference(*named) || !named->generics.empty()) {
                    return std::nullopt; // D-C369: typed where it is checked
                }
                return function_pointer_of(*named, e->span);
            }
            if (qualified_value_end(e->text) != std::string::npos) {
                return std::nullopt; // `m::C.x`: typed where it is checked (Name case)
            }
            if (!scopes.HasLocalRoot(e->text) && !e->type_args) {
                if (const GenericParam* p = ConstParameter(program, e->text)) {
                    return *p->const_type;
                }
            }
            if (e->text.find('.') != std::string::npos && scopes.HasLocalRoot(e->text)) {
                auto dot = e->text.find('.');
                auto root_expr = make_expr();
                root_expr->kind = Expr::Name;
                root_expr->text = e->text.substr(0, dot);
                root_expr->span = e->span;
                auto base = hint_uncached(root_expr);
                auto begin = dot + 1;
                while (base) {
                    dot = e->text.find('.', begin);
                    const auto member_name = e->text.substr(begin, dot - begin);
                    base = member_field_hint(*base, member_name, e->span);
                    if (!base || dot == std::string::npos) {
                        return base;
                    }
                    begin = dot + 1;
                }
                return {};
            }
            return lookup(e->text, e->span).type;
        }
        if (e->kind == Expr::Call &&
            (e->text.empty() || (e->text.find('.') == std::string::npos && scopes.HasLocalRoot(e->text)))) {
            // R4d d2: a call through a fn pointer has the pointer's result type.
            std::optional<Type> callee;
            if (e->text.empty()) {
                callee = hint(e->args[0]);
            } else {
                callee = lookup(e->text, e->span).type;
            }
            return callee && callee->fn_pointer() ? std::optional<Type>{*callee->element}
                                                  : std::optional<Type>{};
        }
        if (e->kind == Expr::Call) {
            auto dot = e->text.find_last_of('.');
            if (dot != std::string::npos && scopes.HasLocalRoot(e->text)) {
                auto object = make_expr();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->span = e->span;
                auto type = hint_uncached(object);
                const auto method = e->text.substr(dot + 1);
                if (type) {
                    return method_call_hint(*type, method, e->type_args.get(), e->span);
                }
                return {};
            }
            if (static_eq_candidate(e)) {
                const Type d = ResolveType(program, unit,
                                            Type{e->text.substr(0, e->text.size() - 3)}, e->span);
                if (BackedEnumeration(program, d) && !enum_method(d, "eq", e->span) &&
                    !impl_method(d, "eq", e->span, true)) {
                    return Type{"bool"};
                }
            }
            auto f = find_function(e->text, e->span);
            if (f && f->async_function && !f->generics.empty()) {
                // R9 s5: a generic async fn's call is its operation's instance, known only once
                // the checked call binds the parameters.
                return std::nullopt;
            }
            // A generic result binds only at the checked call. Shape hints (`T?` vs a payload)
            // keep the unsubstituted result, but while inferring an outer generic call or when the
            // callee takes explicit `f<..>` arguments we substitute them here.
            if (f && !f->generics.empty() && NeedsSubstitution(f->result)) {
                size_t explicit_generics = 0;
                for (const auto& gp : f->generics) {
                    if (!gp.name.starts_with("$Fn")) {
                        ++explicit_generics;
                    }
                }
                if (e->type_args &&
                    (e->type_args->size() == explicit_generics ||
                     e->type_args->size() == f->generics.size()) &&
                    !e->type_args_on_type && f->owner_generics == 0) {
                    const bool bind_all = e->type_args->size() == f->generics.size();
                    Bindings explicit_bound(f->generics.size());
                    bool all = true;
                    size_t arg_i = 0;
                    for (size_t i = 0; i < explicit_bound.size() && arg_i < e->type_args->size();
                         ++i) {
                        if (!bind_all && f->generics[i].name.starts_with("$Fn")) {
                            continue;
                        }
                        const auto& w = (*e->type_args)[arg_i++];
                        if (w.value) {
                            all = false;
                            break;
                        }
                        explicit_bound[i] = ResolveLocalType(program, unit, scopes, w.type, w.span);
                    }
                    if (all) {
                        return substitute(*f, f->result, explicit_bound);
                    }
                }
                if (!infer_hint) {
                    if (f->result.form != Type::Parameter) {
                        return f->result;
                    }
                    // R8 carry: a bare-parameter result named by an explicit argument
                    // (`transmute<const u16*>(x)`) is that type, so a pointer / builtin method
                    // on the call result dispatches like one on a local.
                    const auto index = parameter_index(*f, f->result);
                    if (index && e->type_args && !e->type_args_on_type && f->owner_generics == 0 &&
                        *index < e->type_args->size() && !projection_parts(f->result)) {
                        const auto& w = (*e->type_args)[*index];
                        if (!w.value) {
                            return ResolveLocalType(program, unit, scopes, w.type, w.span);
                        }
                    }
                }
            } else if (f) {
                // R9 step 4: an async fn call is its operation (`block_on(run())`).
                return f->async_function ? EnsureAsyncOperation(program, unit, s, *f) : f->result;
            }
        }
        if (e->kind == Expr::MethodCall) {
            auto type = hint(e->args[0]);
            if (type) {
                return method_call_hint(*type, e->text, e->type_args.get(), e->span);
            }
            return {};
        }
        if (e->kind == Expr::Cast) {
            return ResolveLocalType(program, unit, scopes, e->cast_type, e->span);
        }
        if (e->kind == Expr::Initializer && !e->text.empty()) {
            // A generic literal's hint carries its args (`Holder<u8> { .. }` as a generic
            // call's argument); a bare template literal has no hint of its own.
            Module* owner = nullptr;
            if (!e->type_args && (FindTemplate(program, unit, e->text, &owner).first ||
                                  FindGenericAlias(program, unit, e->text, &owner))) {
                return {};
            }
            return literal_type(*e, std::nullopt);
        }
        if (e->kind == Expr::Member) {
            if (auto base = hint(e->args[0])) {
                return member_field_hint(*base, e->text, e->span);
            }
        }
        if (e->kind == Expr::Length) {
            return Type{"usize"};
        }
        if (e->kind == Expr::RawAddress) {
            auto place = hint(e->args[0]);
            return place ? std::optional<Type>{Type::compose(
                               e->text == "&raw mut" ? Type::Pointer : Type::ConstPointer, *place)}
                         : std::nullopt;
        }
        if (e->kind == Expr::Subslice || e->kind == Expr::PointerMethod) {
            return e->type;
        }
        if (e->kind == Expr::Index) {
            const auto written = hint(e->args[0]);
            auto base = written;
            while (base && (base->reference() || base->form == Type::Owner)) {
                base = *base->element;
            }
            if (e->range_index) { // L1: `xs[a..b]` is a view (`&mut` only from a `&mut` base)
                if (base && base->string_view()) {
                    return *base; // slice 4: text slices are text
                }
                return base && base->form == Type::Array
                           ? std::optional<Type>{Type::compose(
                                 written->form == Type::MutableReference ? Type::MutableReference
                                                                         : Type::SharedReference,
                                 Type::array(*base->element, Type::unsized))}
                           : std::nullopt;
            }
            if (base && base->form == Type::Named && user_operand(*base) &&
                !DistinctStructure(program, *base)) {
                // c7 slice 4: `a[i]` on a user type is its ops::Index Output.
                // A generic owner's index (`ArrayList<T>.index`) binds T from the receiver.
                if (Function* read = index_method(*base, LangItem::Index, "index", e->args[1])) {
                    if (auto output = method_hint(read, *base); output && output->element) {
                        return *output->element;
                    }
                }
                return {};
            }
            return base && (base->form == Type::Array || base->simd())
                       ? std::optional<Type>{*base->element}
                       : std::optional<Type>{};
        }
        if (e->kind == Expr::Unary) {
            if (e->text == "!") {
                return Type{"bool"};
            }
            auto operand = hint(e->args[0]);
            if (auto output = operator_hint(e->text, operand, std::nullopt, nullptr)) {
                return output;
            }
            return operand;
        }
        if (e->kind == Expr::Binary) {
            auto op = e->text;
            if (op == "??") {
                auto left = hint(e->args[0]);
                return left && left->form == Type::Optional ? std::optional<Type>{*left->element}
                                                            : hint(e->args[1]);
            }
            if (op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=" ||
                op == "&&" || op == "||") {
                return Type{"bool"};
            }
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            if (auto output = operator_hint(op, a, b, &e->args[1])) {
                return output;
            }
            if (a && b && (widens(*a, *b) || widens(*b, *a))) {
                return widens(*a, *b) ? b : a; // D935: the operand the other widens into
            }
            if (b && b->simd() && !(a && a->simd())) {
                return b; // H7.7f: `s * v` is a Simd
            }
            return a ? a : b;
        }
        return {};
    }
    // c7 slice 5 (D738): the hint of an operator on a user type is its std::ops method's result
    // (the conformance's Output, `v * 2.0` with `Mul<f32>.Output = W` -> W), not the left type.
    // The same choice as operator_call (left type's conformances, right operand picks among
    // several), without its diagnostics: no / several fits -> no hint. A scalar left with a
    // user right (`k * v`) takes the statement method's result.
    std::optional<Type> operator_hint(std::string_view op, std::optional<Type> left,
                                      std::optional<Type> right, const E* rhs) {
        const auto strip = [](std::optional<Type>& t) {
            while (t && t->reference()) {
                t = *t->element;
            }
        };
        strip(left);
        strip(right);
        const auto entry = operator_interface_method(op, rhs == nullptr, false);
        if (!entry || !left || DistinctStructure(program, *left)) {
            return {};
        }
        const auto [role, method] = *entry;
        const Interface* interface = program.lang_interface(role);
        if (rhs && right && user_operand(*right) && !DistinctStructure(program, *right) &&
            left->form == Type::Named && (left->numeric() || left->name == "bool")) {
            auto found = statement_operator_methods(*left, interface, method, *rhs, (*rhs)->span);
            return found.size() == 1 ? std::optional<Type>{found[0]->result} : std::nullopt;
        }
        if (!interface || !user_operand(*left)) {
            return {};
        }
        const auto key = ConformanceKey(program, *left);
        std::vector<Function*> candidates;
        for (auto it = program.conformance_methods.lower_bound({interface, key, "", ""});
             it != program.conformance_methods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == key;
             ++it) {
            if (std::get<3>(it->first) == method) {
                candidates.push_back(it->second.first);
            }
        }
        if (candidates.size() > 1 && rhs) {
            const bool floating = IsFloatingLiteral(*rhs);
            const bool integral = !floating && (*rhs)->kind == Expr::Integer &&
                                  (*rhs)->literal == Expr::Literal::Number;
            std::erase_if(candidates, [&](Function* f) {
                const Type& param = f->parameters[1].type;
                const Type& want = param.reference() ? *param.element : param;
                return !(right      ? *right == want
                         : floating ? want.floating()
                         : integral ? want.integer()
                                    : false);
            });
        }
        return candidates.size() == 1 ? std::optional<Type>{candidates[0]->result} : std::nullopt;
    }
    Wide fold(const std::string& op, Wide a, Wide b, Type t, Span span) {
        Wide v = 0, low = minimum(t), high = maximum(t);
        auto invalid = [&] {
            s.fail("E0501", "invalid constant arithmetic: '" + op + "' for " + t.name, span);
        };
        if (op == "+%" || op == "-%" || op == "*%") {
            // D49: modulo 2^bits, then reinterpreted as signed; never E0501. Unsigned 256-bit
            // host arithmetic wraps mod 2^256, which 2^bits divides, so the low bits are exact.
            using Bits = unsigned _BitInt(256);
            const Bits x = static_cast<Bits>(a), y = static_cast<Bits>(b);
            const Bits r = (op == "+%"   ? x + y
                            : op == "-%" ? x - y
                                         : x * y) &
                           ((Bits{1} << t.bits()) - 1);
            return t.signed_int() && r > static_cast<Bits>(high)
                       ? static_cast<Wide>(r) - (Wide{1} << t.bits())
                       : static_cast<Wide>(r);
        }
        if (op == "+") {
            v = a + b;
        } else if (op == "-") {
            v = a - b;
        } else if (op == "*") {
            // Bound magnitudes before multiplication (invalid() does not return): a product that
            // passes is within the type's range, so the 256-bit host Wide never overflows (D44).
            Wide aa = a < 0 ? -a : a, bb = b < 0 ? -b : b, limit = (a < 0) != (b < 0) ? -low : high;
            if (bb && aa > limit / bb) {
                invalid();
            }
            v = a * b;
        } else if (op == "/" || op == "%") {
            if (b == 0 || (a == low && b == -1 && t.signed_int())) {
                invalid();
            }
            v = op == "/" ? a / b : a % b;
        } else if (op == "<<" || op == ">>") {
            if (b < 0 || b >= t.bits()) {
                invalid();
            }
            Wide mask = (Wide{1} << t.bits()) - 1;
            if (op == "<<") {
                v = ((a & mask) << static_cast<int>(b)) & mask;
                if (t.signed_int() && v > high) {
                    v -= Wide{1} << t.bits();
                }
            } else {
                v = a >> static_cast<int>(b);
            }
        } else if (op == "&") {
            v = a & b;
        } else if (op == "|") {
            v = a | b;
        } else if (op == "^") {
            v = a ^ b;
        } else if (op == "==") {
            return a == b;
        } else if (op == "!=") {
            return a != b;
        } else if (op == "<") {
            return a < b;
        } else if (op == "<=") {
            return a <= b;
        } else if (op == ">") {
            return a > b;
        } else if (op == ">=") {
            return a >= b;
        } else if (op == "&&") {
            return a && b;
        } else if (op == "||") {
            return a || b;
        }
        if (v < low || v > high) {
            invalid();
        }
        return v;
    }
    static bool text_operand(const Expr& e) {
        return (e.kind == Expr::Integer && e.literal == Expr::Literal::Text) ||
               (e.kind == Expr::Binary && e.interpolation);
    }
    // D601 / D607 (history.md#string-format Typing): `+` on text and `$"..."` fold to one static
    // literal when every operand is constant text. Runtime text has no allocation-free value:
    // `+` refuses it for good (D601); interpolation waits for R5 handlers (D600, D562).
    void concatenate_text(E& e) {
        const Type view = StringViewType(program, s, e->span);
        if (e->interpolation && !e->link_name.empty()) {
            s.fail("E0901",
                   "interpolation alignment and format need a handler target such as "
                   "`buf.try_write($\"...\")`",
                   {e->field_indices[0], e->field_indices[1]});
        }
        for (auto& operand : e->args) {
            if (e->interpolation) {
                expression(operand);
            } else {
                expression(operand, view);
            }
            if (operand->kind == Expr::Integer && operand->literal == Expr::Literal::Text) {
                continue;
            }
            if (e->interpolation) {
                s.fail("E0901",
                       "runtime interpolation needs a handler target such as "
                       "`buf.try_write($\"...\")`; $\"...\" folds only when every hole is "
                       "constant text",
                       operand->span);
            }
            s.fail("E0102",
                   "'+' joins only constant text; runtime text needs $\"{a}{b}\" into a "
                   "target or String.append",
                   operand->span);
        }
        // Grow the longer side in place: a long left chain folds in linear time, and a deep
        // `$"{...}"` nest moves its inner text up instead of copying it per level.
        auto& left = e->args[0]->text;
        auto& right = e->args[1]->text;
        std::string folded;
        if (left.size() >= right.size()) {
            left += right;
            folded = std::move(left);
        } else {
            right.insert(0, left);
            folded = std::move(right);
        }
        e->args.clear();
        e->kind = Expr::Integer;
        e->literal = Expr::Literal::Text;
        e->text = std::move(folded);
        e->interpolation = false;
        e->type = view;
    }
    // A syntactic copy of a receiver path (`buf`, `self.buf`, `*p`), else nullptr: the handler
    // lowering names the receiver once per step, so only side-effect-free paths qualify.
    E receiver_path(const Expr& e) const {
        if (e.kind != Expr::Name && e.kind != Expr::Member && e.kind != Expr::Dereference) {
            return nullptr;
        }
        auto copy = make_expr();
        copy->kind = e.kind;
        copy->text = e.text;
        copy->span = e.span;
        copy->parenthesized = e.parenthesized;
        copy->module_segments = e.module_segments;
        for (const auto& arg : e.args) {
            auto part = receiver_path(*arg);
            if (!part) {
                return nullptr;
            }
            copy->args.push_back(std::move(part));
        }
        return copy;
    }
    E handler_number(uint64_t value, Span span) const {
        auto e = make_expr();
        e->kind = Expr::Integer;
        e->text = std::to_string(value);
        e->span = span;
        return e;
    }
    E handler_cast(E value, const char* type) const {
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->span = value->span;
        cast->cast_type = Type{type};
        cast->args.push_back(std::move(value));
        return cast;
    }
    // `,alignment:format` of one hole (D605 / D611 / D614): alignment = a signed integer
    // literal, format = one of `D X x B` (integers) or `F` (floats, D1116) + optional digits
    // (<= the .NET cap).
    struct HoleFormat {
        int64_t align = 0;
        char spec = 0;
        uint64_t digits = 0;
        bool has_digits = false;
    };
    HoleFormat hole_format(const Expr& join) {
        HoleFormat out;
        if (join.link_name.empty()) {
            return out;
        }
        const Span span = {join.field_indices[0], join.field_indices[1]};
        std::string_view text = join.link_name;
        const auto colon = text.find(':');
        auto align = text.substr(0, colon);
        if (!align.empty()) {
            align.remove_prefix(1); // the ','
            while (!align.empty() && (align.front() == ' ' || align.front() == '\t')) {
                align.remove_prefix(1);
            }
            while (!align.empty() && (align.back() == ' ' || align.back() == '\t')) {
                align.remove_suffix(1);
            }
            bool negative = false;
            if (!align.empty() && (align.front() == '-' || align.front() == '+')) {
                negative = align.front() == '-';
                align.remove_prefix(1);
            }
            uint64_t magnitude = 0;
            const auto [end, error] =
                std::from_chars(align.data(), align.data() + align.size(), magnitude);
            if (align.empty() || error != std::errc{} || end != align.data() + align.size() ||
                magnitude > 999999999) {
                s.fail("E0125",
                       "interpolation alignment must be an integer literal within +-999999999",
                       span);
            }
            out.align =
                negative ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
        }
        if (colon == std::string_view::npos) {
            return out;
        }
        const auto format = text.substr(colon + 1);
        if (format.empty() || std::string_view("DXxBF").find(format[0]) == std::string_view::npos) {
            if (!format.empty() &&
                std::string_view("EeG").find(format[0]) != std::string_view::npos) {
                s.fail("E0901",
                       "float format specifiers `E e G` are not implemented yet; floats take "
                       "`F[n]` or no specifier",
                       span);
            }
            s.fail("E0125",
                   "unknown format specifier; integers take `D`, `X`, `x` or `B`, floats `F`",
                   span);
        }
        out.spec = format[0];
        const auto digits = format.substr(1);
        out.has_digits = !digits.empty();
        if (!digits.empty()) {
            const auto [end, error] =
                std::from_chars(digits.data(), digits.data() + digits.size(), out.digits);
            if (error != std::errc{} || end != digits.data() + digits.size() ||
                out.digits > 999999999) {
                s.fail("E0125", "format precision must be a decimal number from 0 to 999999999",
                       span);
            }
        }
        return out;
    }
    // R5.9a (history.md#string-format Handlers, D608 / D610 / D842): `buf.try_write($"a{x,4:X}b")`
    // on a `std::fmt::Buffer` becomes `buf.fmt_finish(buf.fmt_begin(), buf.fmt_literal("a"),
    // buf.fmt_unsigned(..), ..)`, a call whose `Slice<bool>` of steps all run left to right before
    // the receiver borrow (operands_first): every hole runs once even after an overflow. SA.6 slice
    // 2 (D-C295): std's `fmt::Handler` marker interface; null while std::fmt is not loaded (then no
    // type is a handler).
    const Interface* handler_marker() const {
        return program.lang_interface(LangItem::Handler);
    }
    const Interface* describe_interface() const {
        return program.lang_interface(LangItem::Describe);
    }
    bool interpolation_handler(E& e) {
        // `buf.try_write(..)` / `s.write(..)` on a local parses as a dotted Call (args = the
        // arguments); `self.buf.try_write(..)` / `(*p).write(..)` as a MethodCall (args[0] =
        // receiver); `String.format(..)` as a qualified Call on `std::string::String`.
        // The receiver probe runs on a copy; `e` is rewritten only once the target is confirmed,
        // so unrelated calls keep their original AST shape.
        if (e->type_args && !e->type_args->empty()) {
            return false;
        }
        const auto dot = e->text.find_last_of('.');
        const bool dotted = e->kind == Expr::Call;
        if (dot == std::string::npos && dotted) {
            return false;
        }
        const std::string_view method =
            dotted ? std::string_view(e->text).substr(dot + 1) : std::string_view(e->text);
        const bool is_try_write = method == "try_write";
        const bool is_write = method == "write";
        const bool is_format = dotted && method == "format";
        if (!is_try_write && !is_write && !is_format) {
            return false;
        }
        const auto is_std_string_name = [&](const std::string& type_name) {
            if (auto member = FindModuleMember(program, unit, type_name)) {
                return member->first->name == "std.string" && member->second == "String";
            }
            if (const auto* sym = FindImportedSymbol(unit, type_name)) {
                return sym->kind == Unit::ImportedSymbol::Structure && sym->name == "String" &&
                       program.units[sym->unit]->module.name == "std.string";
            }
            return unit.module.name == "std.string" && type_name == "String";
        };
        const auto dotted_receiver = [&] {
            auto receiver = make_expr();
            receiver->kind = Expr::Name;
            receiver->text = e->text.substr(0, dot);
            receiver->span = e->span;
            return receiver;
        };
        const Span span = e->span;
        std::string format_tmp;
        std::string format_type_prefix;
        E receiver;
        E chain;
        if (is_format) {
            if (e->args.size() != 1 || !text_operand(*e->args[0]) || scopes.HasLocalRoot(e->text)) {
                return false;
            }
            format_type_prefix = e->text.substr(0, dot);
            if (!is_std_string_name(format_type_prefix)) {
                return false;
            }
            format_tmp = "$fmt" + std::to_string(print_handlers++);
            receiver = make_expr();
            receiver->kind = Expr::Name;
            receiver->text = format_tmp;
            receiver->span = span;
            chain = std::move(e->args[0]);
        } else if (dotted) {
            if (e->args.size() != 1 || !text_operand(*e->args[0]) || !scopes.HasLocalRoot(e->text)) {
                return false;
            }
            E probe = dotted_receiver();
            expression(probe);
            const Type* target = &probe->type;
            while (target->reference() || target->form == Type::Owner) {
                target = target->element.get();
            }
            const auto* marker = handler_marker();
            if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
                return false;
            }
            if (is_write && !is_owned_string_type(*target)) {
                return false;
            }
            receiver = dotted_receiver();
            chain = std::move(e->args[0]);
        } else {
            if (e->args.size() != 2 || !text_operand(*e->args[1])) {
                return false;
            }
            E probe = receiver_path(*e->args[0]);
            if (!probe) {
                return false;
            }
            expression(probe);
            const Type* target = &probe->type;
            while (target->reference() || target->form == Type::Owner) {
                target = target->element.get();
            }
            const auto* marker = handler_marker();
            if (target->form != Type::Named || !marker || !satisfies(*target, marker)) {
                return false;
            }
            if (is_write && !is_owned_string_type(*target)) {
                return false;
            }
            receiver = std::move(e->args[0]);
            chain = std::move(e->args[1]);
        }
        // The left spine of the `+` chain, last piece first: each join's right operand with
        // the join's `,alignment:format`, then the leading text segment.
        std::vector<std::pair<E, HoleFormat>> pieces;
        E* node = &chain;
        while ((*node)->kind == Expr::Binary && (*node)->interpolation) {
            pieces.emplace_back(std::move((*node)->args[1]), hole_format(**node));
            node = &(*node)->args[0];
        }
        pieces.emplace_back(std::move(*node), HoleFormat{});
        std::reverse(pieces.begin(), pieces.end());
        const auto step = [&](const char* step_method) {
            auto call = make_expr();
            call->kind = Expr::MethodCall;
            call->text = step_method;
            call->span = span;
            call->args.push_back(receiver_path(*receiver));
            return call;
        };
        auto finish = step("fmt_finish");
        finish->operands_first = true;
        finish->args.push_back(step("fmt_begin"));
        for (auto& [value, format] : pieces) {
            const bool literal = value->kind == Expr::Integer &&
                                 value->literal == Expr::Literal::Text && format.align == 0 &&
                                 format.spec == 0;
            if (literal) {
                if (!value->text.empty()) {
                    auto call = step("fmt_literal");
                    call->args.push_back(std::move(value));
                    finish->args.push_back(std::move(call));
                }
                continue;
            }
            const Span at = value->span;
            expression(value);
            value->prechecked = true;
            const Type type = value->type;
            const auto align = [&](Expr& call) {
                auto number = handler_number(
                    static_cast<uint64_t>(format.align < 0 ? -format.align : format.align), at);
                if (format.align < 0) {
                    auto negate = make_expr();
                    negate->kind = Expr::Unary;
                    negate->text = "-";
                    negate->span = at;
                    negate->args.push_back(std::move(number));
                    number = std::move(negate);
                }
                call.args.push_back(std::move(number));
            };
            if (type.form == Type::Named && type.integer()) {
                if (type.bits() > 64) {
                    s.fail("E0901", "128-bit interpolation holes are not implemented yet", at);
                }
                if (format.spec == 'F') {
                    s.fail("E0125",
                           "`F` formats float holes; integer holes take `D`, `X`, `x` or `B`", at);
                }
                const char spec = format.spec ? format.spec : 'D';
                // Signed: std prints `X` / `x` / `B` as the two's-complement bits of the
                // hole's own width (.NET), so the width travels along.
                const bool signed_hole = type.signed_int();
                auto call = step(signed_hole ? "fmt_signed" : "fmt_unsigned");
                call->args.push_back(handler_cast(std::move(value), signed_hole ? "i64" : "u64"));
                if (signed_hole) {
                    call->args.push_back(handler_number(static_cast<uint64_t>(type.bits()), at));
                }
                align(*call);
                call->args.push_back(handler_number(static_cast<unsigned char>(spec), at));
                call->args.push_back(handler_number(format.digits, at));
                finish->args.push_back(std::move(call));
                continue;
            }
            // R5.9b (D1115 / D1116): `{v}` = shortest round trip, `{v:F3}` = fixed, `F` alone
            // = `F2` (.NET); f32 travels as its exact f64 with its width, for its own digits.
            if (type.form == Type::Named && type.floating()) {
                if (format.spec != 0 && format.spec != 'F') {
                    s.fail("E0125",
                           "float holes take `F[n]` or no specifier; `D`, `X`, `x` and `B` "
                           "format integers",
                           at);
                }
                const bool single = type == Type{"f32"};
                auto call = step("fmt_float");
                call->args.push_back(single ? handler_cast(std::move(value), "f64")
                                            : std::move(value));
                call->args.push_back(handler_number(single ? 32 : 64, at));
                align(*call);
                call->args.push_back(handler_number(static_cast<unsigned char>(format.spec), at));
                call->args.push_back(handler_number(
                    format.spec == 'F' && !format.has_digits ? 2 : format.digits, at));
                finish->args.push_back(std::move(call));
                continue;
            }
            // SA.7 (D-C304): a named type conforming to `fmt::Describe` (`String`, `io::Error`,
            // user error types) formats as its `description()` text; no name match. A type
            // parameter bounded by it (`T: fmt::Describe`) qualifies and lowers to the bound call.
            const bool nameable = type.form == Type::Named || type.form == Type::Parameter;
            const auto* describe = nameable ? describe_interface() : nullptr;
            const bool described = describe && satisfies(type, describe);
            const bool text = type.string_view() || described;
            if (format.spec != 0 && (text || type == Type{"bool"} || type.character())) {
                s.fail("E0125",
                       "format specifiers apply to integer and float holes only; bool, char "
                       "and text holes take an alignment alone",
                       at);
            }
            if (text) {
                if (described) {
                    auto view = make_expr();
                    view->kind = Expr::MethodCall;
                    view->text = "description";
                    view->span = at;
                    view->args.push_back(std::move(value));
                    value = std::move(view);
                }
                auto call = step("fmt_text");
                call->args.push_back(std::move(value));
                align(*call);
                finish->args.push_back(std::move(call));
                continue;
            }
            if (type == Type{"bool"} || type.character()) {
                auto call = step(type.character() ? "fmt_char" : "fmt_bool");
                call->args.push_back(std::move(value));
                align(*call);
                finish->args.push_back(std::move(call));
                continue;
            }
            if (value->kind == Expr::Name && value->text == "$e") {
                s.fail("E0107",
                       "main's error type cannot be printed: 'fails E' needs an integer, bool, "
                       "char, text or a type conforming to 'fmt::Describe'",
                       at);
            }
            s.fail("E0102",
                   "this hole type cannot be formatted: holes take integers, floats, bool, "
                   "char, StringView or a type conforming to 'fmt::Describe'",
                   at);
        }
        // The steps travel as one `Slice<bool>` view of a caller temp array (the R5.8a pack
        // form; std spells no `params`, which tools/fmt-cx does not parse yet).
        auto literal = make_expr();
        literal->kind = Expr::ArrayLiteral;
        literal->span = span;
        for (size_t i = 1; i < finish->args.size(); ++i) {
            literal->args.push_back(std::move(finish->args[i]));
        }
        finish->args.resize(1);
        auto pack = make_expr();
        pack->kind = Expr::Borrow;
        pack->text = "&";
        pack->span = span;
        pack->params_pack = true;
        pack->args.push_back(std::move(literal));
        finish->args.push_back(std::move(pack));
        if (is_try_write) {
            e = std::move(finish);
            return true;
        }
        const auto make_builtin_assert = [&](bool holds, const std::string& link_msg) {
            auto cond = make_expr();
            cond->kind = Expr::Boolean;
            cond->text = holds ? "true" : "false";
            cond->span = span;
            cond->type = Type{"bool"};
            cond->constant = Wide{holds ? 1 : 0};
            cond->prechecked = true;
            auto check = make_expr();
            check->kind = Expr::PointerMethod;
            check->text = "assert";
            check->link_name = link_msg;
            check->span = span;
            check->type = Type{"void"};
            check->prechecked = true;
            check->args.push_back(std::move(cond));
            return check;
        };
        const auto wrap_panic_on_err = [&](E attempt, const char* oom_msg) {
            auto ok_arm = make_match_arm();
            ok_arm->span = span;
            ok_arm->variant = ".ok";
            ok_arm->positional = true;
            ok_arm->expr = make_builtin_assert(true, oom_msg);

            auto err_arm = make_match_arm();
            err_arm->span = span;
            err_arm->wildcard = true;
            err_arm->expr =
                make_builtin_assert(false, std::string("P0009: assertion failed: ") + oom_msg);

            auto checked = make_expr();
            checked->kind = Expr::Match;
            checked->span = span;
            checked->args.push_back(std::move(attempt));
            checked->arms.push_back(std::move(ok_arm));
            checked->arms.push_back(std::move(err_arm));
            return checked;
        };
        if (is_write) {
            e = wrap_panic_on_err(std::move(finish), "String.write: out of memory");
            return true;
        }
        // `String.format($"...")`: `{ var $fmtN = String.new(); <checked write>; move $fmtN }`
        // packaged in a single-arm wildcard match so value/expression contexts accept it uniformly.
        auto init = make_expr();
        init->kind = Expr::Call;
        init->text = format_type_prefix + ".new";
        init->module_segments = e->module_segments;
        init->span = span;
        auto binding = make_stmt();
        binding->kind = Stmt::Binding;
        binding->span = span;
        binding->name = format_tmp;
        binding->mutable_binding = true;
        binding->expr = std::move(init);
        auto write_stmt = make_stmt();
        write_stmt->kind = Stmt::Expression;
        write_stmt->span = span;
        write_stmt->expr = wrap_panic_on_err(std::move(finish), "String.format: out of memory");
        auto body = make_stmt();
        body->kind = Stmt::Block;
        body->span = span;
        body->statements.push_back(std::move(binding));
        body->statements.push_back(std::move(write_stmt));
        auto out_name = make_expr();
        out_name->kind = Expr::Name;
        out_name->text = format_tmp;
        out_name->span = span;
        auto moved = make_expr();
        moved->kind = Expr::Move;
        moved->text = "move";
        moved->span = span;
        moved->args.push_back(std::move(out_name));
        auto arm = make_match_arm();
        arm->span = span;
        arm->wildcard = true;
        arm->body = std::move(body);
        arm->expr = std::move(moved);
        auto outer = make_expr();
        outer->kind = Expr::Match;
        outer->span = span;
        outer->args.push_back(handler_number(0, span));
        outer->arms.push_back(std::move(arm));
        e = std::move(outer);
        return true;
    }
    // Only name the operand type once expression checking has resolved it. A missing
    // enclosing failure contract is diagnosed before inspecting the operand.
    [[noreturn]] void reject_try(diagnostic_rules::Rule rule, const Expr& attempt,
                                 std::string message, std::string note,
                                 const Expr* operand = nullptr) {
        auto diagnostic = diagnostic_rules::error(s, rule, attempt.span, std::move(message),
                                                  attempt.kind == Expr::New   ? "try-new"
                                                  : attempt.text == "$return" ? "return"
                                                                              : "try",
                                                  std::move(note));
        auto& origins = diagnostic.facts->origin;
        if (operand) {
            const auto& t = operand->type;
            origins.push_back(
                {"expression", s.locate(operand->span),
                 t.form == Type::Result
                     ? "this expression fails with " + display_diagnostic_type(program, *t.error)
                     : "this expression has type " + display_diagnostic_type(program, t)});
        }
        if (current_function && current_function->body) {
            Span signature{current_function->span.start, current_function->body->span.start};
            if (signature.start < signature.end && signature.end <= s.text.size()) {
                origins.push_back({"contract", s.locate(signature),
                                   result.form == Type::Result
                                       ? "the enclosing function returns " +
                                             display_diagnostic_type(program, result)
                                       : "this function has no failure contract"});
            }
        }
        s.fail(std::move(diagnostic));
    }
    // Every value borrow analysis and lowering track spends its result positions here.
    void expression(E& e, ExpectedType expected = {}, ExpectedType callback_result = {}) {
        expression_value(e, expected, callback_result);
        ChargeValueResults(program, s, e->type, e->span);
    }
    void expression_value(E& e, ExpectedType expected, ExpectedType callback_result = {}) {
        if (e->prechecked) {
            allow_unsized = false;
            allow_index_widening = false;
            return;
        }
        const bool index_widening = allow_index_widening;
        allow_index_widening = false;
        if ((e->kind == Expr::MethodCall || e->kind == Expr::Call) && !e->args.empty() &&
            interpolation_handler(e)) {
            expression_value(e, expected);
            return;
        }
        invalidate_hint(e.get());
        const bool unsized_allowed = allow_unsized;
        allow_unsized = false;
        validate_qualification(e);
        expand_name(e);
        const Type* constructor_context = expected ? &*expected : nullptr;
        while (constructor_context && constructor_context->form == Type::Optional) {
            constructor_context = constructor_context->element.get();
        }
        if (e->kind == Expr::Call && (e->text == "ok" || e->text == "err") &&
            (!functions.contains(e->text) ||
             (constructor_context && constructor_context->form == Type::Result))) {
            if (!constructor_context || constructor_context->form != Type::Result) {
                s.fail("E0102", "ok/err constructors require an expected Result<T, E> type",
                       e->span);
            }
            bool ok = e->text == "ok";
            size_t count = ok && constructor_context->element->name == "void" ? 0 : 1;
            if (e->args.size() != count) {
                s.fail("E0102", "incorrect result constructor payload count", e->span);
            }
            e->kind = Expr::Variant;
            e->text = ok ? ".ok" : ".err";
            e->field_names.assign(count, "payload");
            e->result_constructor = true;
        }
        // An expected `E?` wraps below: the constant is checked against E there (HX1.5).
        if ((e->kind == Expr::Name || (e->kind == Expr::Variant && e->args.empty())) &&
            !(expected && expected->form == Type::Optional) && c_enum_constant(e, expected)) {
            // R6a.7 slice 3: `Status.ok` / `.ok` against an expected c enum
            if (expected) {
                coerce(e, *expected);
            }
            return;
        }
        const Enumeration* declared_variant =
            e->kind == Expr::Initializer ? bare_generic_variant(*e) : nullptr;
        if (declared_variant) {
            e->kind = Expr::Variant; // D485: the Variant case infers or takes `expected`
        } else if (e->kind == Expr::Name || e->kind == Expr::Initializer) {
            if (auto resolved = variant_named(e->text, e->span, expected, e.get())) {
                declared_variant = resolved->first;
                e->kind = Expr::Variant;
            }
        }
        // Presence is contextual: a fresh/copyable payload can initialize its optional type.
        // Existing optionals retain their identity rather than being silently unwrapped or widened.
        if (expected && expected->form == Type::Optional && e->kind != Expr::Null &&
            e->kind != Expr::Match) {
            auto natural = hint(e);
            if ((!natural && !returns_bare_parameter(e)) ||
                (natural && natural->form != Type::Optional) ||
                (natural && *natural == *expected->element)) {
                expression(e, *expected->element);
                auto present = make_expr();
                present->kind = Expr::Present;
                present->span = e->span;
                present->type = *expected;
                present->args.push_back(std::move(e));
                e = std::move(present);
                return;
            }
        }
        switch (e->kind) {
        case Expr::Await: {
            await_expression(e);
            break;
        }
        case Expr::Try: {
            if (defer_depth > 0) {
                s.fail("E0303", "`try` cannot leave a `defer`", e->span);
            }
            if (result.form != Type::Result) {
                reject_try(diagnostic_rules::try_contract, *e,
                           "try requires an enclosing fallible function with the same error type",
                           "Handle the result locally or review the enclosing failure contract.");
            }
            if (e->args[0]->kind == Expr::Call &&
                (e->args[0]->text == "ok" || e->args[0]->text == "err")) {
                auto target = Type::result(expected.value_or(*result.element), *result.error);
                target = ResolveType(program, unit, target, e->span);
                expression(e->args[0], target);
            } else if (e->args[0]->kind == Expr::New) {
                // RF1.l (spec 6): `try new T { .. }` = the fallible `new`, whose operand is
                // `own T fails AllocError` (out of memory -> `AllocError.out_of_memory`).
                e->args[0]->text = "try";
                expression(e->args[0]);
            } else {
                expression(e->args[0]);
            }
            if (e->args[0]->type.form != Type::Result) {
                reject_try(diagnostic_rules::try_operand, *e,
                           "try requires exactly the enclosing function's error type",
                           "Use the value directly. Only a Result can propagate a failure.",
                           e->args[0].get());
            }
            if (e->text == "$return") {
                // wrap_return inserts this try even for a void success payload.
                move_return_value(e->args[0]);
            }
            e->wrap = -1;
            if (*e->args[0]->type.error != *result.error) {
                e->wrap = wrap_variant(*result.error, *e->args[0]->type.error, e->span);
                if (e->wrap < 0) {
                    reject_try(diagnostic_rules::try_mismatch, *e,
                               "try requires the enclosing function's error type or an error enum "
                               "variant that wraps it",
                               "Handle the error locally or review whether the enclosing error "
                               "should have an explicit `wraps` variant.",
                               e->args[0].get());
                }
            }
            e->type = *e->args[0]->type.element;
            break;
        }
        case Expr::Match:
            check_match(*e, expected, false);
            break;
        case Expr::ArrayLiteral: {
            if (expected && expected->simd()) {
                // H7.3 (spec SIMD rule 2): `let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`, one value
                // per lane.
                if (e->args.size() != expected->length) {
                    s.fail("E0102",
                           "Simd literal has " + std::to_string(e->args.size()) +
                               " lanes; expected " + std::to_string(expected->length),
                           e->span);
                }
                for (auto& element : e->args) {
                    expression(element, *expected->element);
                }
                e->type = *expected;
                break;
            }
            if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
                s.fail("E0102", "an array literal requires an expected fixed array type T[N]",
                       e->span);
            }
            if (expected->length_expr || e->args.size() != expected->length) {
                s.fail("E0102",
                       "array literal has " + std::to_string(e->args.size()) +
                           " elements; expected " +
                           (expected->length_expr ? expected->length_text.str()
                                                  : std::to_string(expected->length)),
                       e->span);
            }
            for (auto& element : e->args) {
                expression(element, *expected->element);
            }
            e->type = *expected;
            break;
        }
        case Expr::ArrayRepeat: {
            if (!expected || expected->form != Type::Array || expected->length == Type::unsized) {
                s.fail("E0102", "a repeat literal requires an expected fixed array type T[N]",
                       e->span);
            }
            const LocalNames locals = LocalBindingNames(scopes);
            const PlaceholderScope placeholder_scope;
            LengthFold count = [&] {
                AstArenaPauseGuard pause;
                return FoldLengthNode(program, unit, *e->count, &locals);
            }();
            if (count.expr) {
                const std::string got_text = canonical_length_text(*count.expr);
                if (!expected->length_expr || got_text != expected->length_text) {
                    s.fail("E0102",
                           "repeat literal has length '" + got_text + "'; expected " +
                               (expected->length_expr ? expected->length_text.str()
                                                      : std::to_string(expected->length)),
                           e->count->span);
                }
                e->count = to_shared_expr(std::move(count.expr));
            } else {
                if (count.value > Wide{INT64_MAX}) {
                    s.fail("E0002", "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                           e->count->span);
                }
                if (expected->length_expr ||
                    static_cast<uint64_t>(count.value) != expected->length) {
                    s.fail("E0102",
                           "repeat literal has " +
                               std::to_string(static_cast<uint64_t>(count.value)) +
                               " elements; expected " +
                               (expected->length_expr ? expected->length_text.str()
                                                      : std::to_string(expected->length)),
                           e->count->span);
                }
            }
            // DF.1a: `[null; N]` fills each slot with a fresh `null` (no value is copied).
            if (!expected->element->copyable() &&
                !(repeat_in_static_or_const && !expected->element->needs_cleanup()) &&
                (expected->element->form != Type::Optional || e->args[0]->kind != Expr::Null)) {
                s.fail("E0102",
                       "a repeat literal requires a copyable element type or the constant `null`",
                       e->span);
            }
            expression(e->args[0], *expected->element);
            e->type = *expected;
            break;
        }
        case Expr::Index: {
            if (e->range_index) {
                subslice(e, expected);
                break;
            }
            if (index_operator(e, expected)) {
                break; // c7 slice 4: `*a.index(i)` on a user type
            }
            {
                PlaceMark base{place_operands, e->args[0].get()};
                array_base(e->args[0]);
            }
            check_index_operand(e->args[1]);
            const auto& base = e->args[0]->type;
            if (e->args[1]->constant && !base.length_expr && base.length != Type::unsized &&
                *e->args[1]->constant >= static_cast<Wide>(base.length)) {
                s.fail("E0501", "constant index is out of bounds for " + base.name,
                       e->args[1]->span);
            }
            e->type = *base.element;
            if (e->args[0]->packed_align != 0) {
                // H3.2a: an element of an array field of a packed record.
                const uint64_t natural = natural_alignment(e->type);
                e->packed_align = e->args[0]->packed_align < natural ? e->args[0]->packed_align : 0;
            }
            e->is_place = true;
            e->mutable_place = e->args[0]->mutable_place;
            raw_value_check(*e);
            break;
        }
        case Expr::Length:
            throw std::logic_error("internal error: length expression checked twice");
        case Expr::Subslice:
            throw std::logic_error("internal error: slice expression checked twice");
        case Expr::Variant: {
            if (expected && e->args.empty() && flag_literal(e, *expected)) {
                break;
            }
            if (expected && expected->form == Type::Result && !e->result_constructor) {
                reject_mismatch(e, *expected, "results are constructed with ok(...) or err(...)",
                                true, declared_variant);
            }
            std::vector<bool> checked;
            std::optional<Type> instance = expected;
            if (auto inferred = infer_literal(e, expected, checked)) {
                instance = std::move(inferred); // D485: `Opt.some { v: 3 as u8 }`
            }
            auto variant = variant_named(e->text, e->span, instance, e.get());
            if (!variant) {
                s.fail("E0102", "unknown enum constructor", e->span);
            }
            e->type = variant->first->type;
            e->symbol = static_cast<int>(variant->second);
            {
                const Enumeration& base =
                    variant->first->instance_of ? *variant->first->instance_of : *variant->first;
                if (!e->text.starts_with('.')) {
                    if (const auto info = FindDeprecation(base.annotations)) {
                        EmitDeprecationWarning(program, unit, s, e->span, base.name, *info,
                                                 &base);
                    }
                }
                WarnVariantDeprecated(program, unit, s, *variant->first, variant->second, e->span);
            }
            links_.IndexVariant(e->text, e->span, *variant->first, variant->second);
            std::set<size_t> seen;
            for (size_t i = 0; i < e->args.size(); ++i) {
                auto [field, index] = variant_field(*variant->first, variant->second,
                                                    e->field_names[i], e->args[i]->span);
                if (!seen.insert(index).second) {
                    s.fail("E0101", "duplicate enum initializer field", e->args[i]->span);
                }
                e->field_indices.push_back(index);
                if (i < checked.size() && checked[i]) {
                    coerce(e->args[i], field->type);
                } else {
                    expression(e->args[i], field->type);
                }
            }
            if (seen.size() != variant->first->variants[variant->second].fields.size()) {
                s.fail("E0103", "missing required enum payload field", e->span);
            }
            break;
        }
        case Expr::New: {
            const bool fallible = e->text == "try";
            if (e->args[0]->kind == Expr::Name && e->args[0]->text.starts_with("$closure")) {
                if (fallible) {
                    s.fail("E0901", "`try new` of a closure is not supported yet", e->span);
                }
                boxed_closure(e, expected, callback_result);
                break;
            }
            validate_qualification(e->args[0]); // `new Pair<T> { .. }`: E0901 (R4c c1)
            auto type = literal_type(*e->args[0], {});
            expression(e->args[0], type);
            // R4b b6 (spec 6): a ref struct's loans are scoped; never heap storage.
            if (e->args[0]->type.contains_ref_struct()) {
                diagnostic_rules::fail(
                    s, diagnostic_rules::storage_boxed_ref_struct, e->span,
                    "a ref struct cannot be placed in owned storage (`new`)" +
                        BorrowedInstanceNote(program, e->args[0]->type),
                    "allocate", "Store an owned value and borrow it locally when needed.", {},
                    {{"expression", e->args[0]->span, "this value carries a borrow"}});
            }
            // DF.4a (D-C319): an owner drops its payload, so a linear one could only leak.
            if (e->args[0]->type.contains_linear()) {
                std::string message = "a linear value cannot be placed in owned storage (`new`)";
                message += LinearConsumeHint(program, e->args[0]->type);
                diagnostic_rules::fail(
                    s, diagnostic_rules::linear_storage, e->span, std::move(message), "allocate",
                    "Keep this value outside owned storage and consume it explicitly.", {},
                    {{"expression", e->args[0]->span, "this value carries a linear obligation"}});
            }
            // R5.1a: `new` allocates at the payload's alignment (no over-alignment refusal).
            e->type = Type::compose(Type::Owner, std::move(type));
            if (fallible) {
                // args[1] = the `AllocError.out_of_memory` value the failure path returns.
                const auto* alloc_error = program.lang_enum(LangItem::AllocError);
                if (!alloc_error) {
                    reject_try(
                        diagnostic_rules::try_allocation, *e,
                        "`try new` fails `AllocError`: `import std::memory::AllocError;`",
                        "Import std::memory::AllocError and check the enclosing failure contract.");
                }
                const Type error = alloc_error->type;
                auto failure = make_expr();
                failure->kind = Expr::Variant;
                failure->text = ".out_of_memory";
                failure->span = e->span;
                e->args.push_back(std::move(failure));
                expression(e->args[1], error);
                e->type = Type::result(std::move(e->type), error);
            }
            break;
        }
        case Expr::PlaceValue:
            break;
        case Expr::Temporary:
            throw std::logic_error("internal error: a receiver temporary was checked twice");
        case Expr::Borrow:
            if (e->params_pack) {
                params_pack(e, expected);
                break;
            }
            if (e->args[0]->kind == Expr::Index && e->args[0]->range_index) {
                // L1 (D632): `&xs[a..b]` / `&mut xs[a..b]` is the view itself (`Slice` /
                // `SliceMut`), not a borrow of one.
                auto view = std::move(e->args[0]);
                view->span = e->span;
                const int access = e->text == "&mut" ? 1 : 0;
                e = std::move(view);
                subslice(e, expected, access);
                break;
            }
            allow_unsized = true;
            {
                PlaceMark operand{place_operands, e->args[0].get()};
                BorrowRoot borrow(borrowed_root, e->args[0].get());
                const auto& op_kind = e->args[0]->kind;
                std::optional<Type> operand_expected;
                if (e->text == "&" && expected && expected->form == Type::SharedReference &&
                    expected->element && !expected->slice() &&
                    (op_kind == Expr::Integer || op_kind == Expr::Float ||
                     op_kind == Expr::Boolean || op_kind == Expr::Null ||
                     op_kind == Expr::Variant || op_kind == Expr::Initializer ||
                     op_kind == Expr::ArrayLiteral || op_kind == Expr::ArrayRepeat ||
                     op_kind == Expr::Unary)) {
                    operand_expected = *expected->element;
                }
                // A borrowed pointer or interface gives a concrete signature.
                // Otherwise keep the immediate generic bound's result, if any.
                if (expected && expected->reference() && expected->element &&
                    expected->element->signature_leaf()) {
                    callback_result = expected->element.get();
                }
                expression(e->args[0], operand_expected, callback_result);
            }
            allow_unsized = false;
            // A fat closure owner has no addressable Fn payload. Leave the borrow on
            // the owner for fn_interface_coercion, even when the signatures match.
            if (expected && expected->reference() && e->args[0]->type.form == Type::Owner &&
                !is_owned_interface_type(e->args[0]->type) &&
                *expected->element == *e->args[0]->type.element) {
                dereference_one(e->args[0]);
            }
            if (!e->args[0]->is_place) {
                if (e->text == "&" && e->args[0]->type.name != "void" &&
                    e->args[0]->type.name != "never") {
                    // DF.6b e8 (D-DF3): `&expr` on a value expression binds a statement temporary.
                    auto temporary = make_expr();
                    temporary->kind = Expr::Temporary;
                    temporary->span = e->args[0]->span;
                    temporary->type = e->args[0]->type;
                    temporary->symbol = symbols_.FreshId(temporary->span);
                    temporary->is_place = true;
                    temporary->args.push_back(std::move(e->args[0]));
                    e->args[0] = std::move(temporary);
                } else {
                    s.fail("E0106", "a borrow requires an addressable place", e->span);
                }
            }
            if (foreign_root(*e->args[0]) >= 0) {
                // Spec 14: no safe reference to foreign storage (its lifetime, aliasing and
                // synchronization are the C side's); a raw address is the explicit form.
                s.fail("E0601",
                       "a safe reference to C storage cannot be formed; take `&raw` / "
                       "`&raw mut` in an `unsafe { }` block",
                       e->span);
            }
            if (e->text == "&mut" && !e->args[0]->mutable_place && !mutable_index(*e->args[0])) {
                s.fail("E0104", "an exclusive borrow requires a mutable place", e->span);
            }
            refuse_packed_borrow(*e->args[0], "`" + e->text + "`");
            e->type =
                Type::compose(e->text == "&mut" ? Type::MutableReference : Type::SharedReference,
                              e->args[0]->type);
            // An explicit borrow of a fixed array forms a view of the same mutability where one
            // is expected: `&a` a Slice<T>, `&mut a` a SliceMut<T>.
            if (expected && expected->slice() && e->type.form == expected->form &&
                e->args[0]->type.form == Type::Array &&
                *e->args[0]->type.element == *expected->element->element) {
                e->type = *expected;
            }
            break;
        case Expr::RawAddress: {
            // Spec 15 Raw memory rule 2: safe, no reference made (the borrow engine checks
            // only the place's move state, D579). `&raw mut` needs a mutable place.
            {
                // `&raw *p` / `&raw (*p).f[i]`: the projected `*p` is no access (op 2 safe form);
                // an index operand (`&raw a[*p]`) still reads.
                Expr* projected = e->args[0].get();
                while (projected->kind == Expr::Member || projected->kind == Expr::Index) {
                    projected = projected->args[0].get();
                }
                const bool marked =
                    projected->kind == Expr::Dereference && raw_operands.insert(projected).second;
                struct Unmark {
                    std::unordered_set<const Expr*>& set;
                    const Expr* expr;
                    bool active;
                    ~Unmark() {
                        if (active) {
                            set.erase(expr);
                        }
                    }
                } unmark{raw_operands, projected, marked};
                PlaceMark operand{place_operands, e->args[0].get()};
                expression(e->args[0]);
            }
            const auto& place = *e->args[0];
            if (!place.is_place) {
                s.fail("E0836", "`&raw` operand is not a place", e->span);
            }
            refuse_bitfield_borrow(place, "`" + e->text + "`");
            const bool writable = e->text == "&raw mut";
            if (writable && !place.mutable_place && !mutable_index(*e->args[0])) {
                if (foreign_root(place) >= 0) {
                    s.fail("E0602", "`&raw mut` of read-only C storage (`extern C let`)", e->span);
                }
                s.fail("E0104", "`&raw mut` requires a mutable place", e->span);
            }
            e->type = Type::compose(writable ? Type::Pointer : Type::ConstPointer, place.type);
            // Catalogue A23: the address of an Indirect parameter's slot may escape the call.
            const Expr* root = &place;
            while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                   !root->args[0]->type.reference()) {
                root = root->args[0].get();
            }
            if (root->kind == Expr::Name && root->link_name.empty() && current_function) {
                for (auto& p : current_function->parameters) {
                    p.raw_address = p.raw_address || p.symbol == root->symbol;
                }
            }
            break;
        }
        case Expr::Dereference: {
            // `**p` reads through the reference stored at `*p`; no loan is copied out.
            PlaceMark operand{place_operands, e->args[0].get()};
            expression(e->args[0]);
        }
            if (e->args[0]->type.pointer()) {
                // Spec 15 Raw memory rule 3 / history.md#raw-memory op 2: `*p` as a place (read,
                // write, projection) is unsafe; `&raw *p` (and `&raw (*p).f`) only computes an
                // address.
                if (unsafe_depth == 0 && !raw_operands.contains(e.get())) {
                    diagnostic_rules::require_unsafe(
                        s,
                        "dereferencing a raw pointer requires an `unsafe { }` block (the "
                        "pointer must be valid, aligned and point to a live value)",
                        e->span);
                }
                e->type = *e->args[0]->type.element;
                if (const auto opaque = program.structures->find(e->type.name);
                    e->type.form == Type::Named && opaque != program.structures->end() &&
                    opaque->second->c_opaque && !raw_operands.contains(e.get())) {
                    // HX1.5 (L622): a c opaque pointee (`Op*`, `H*` with `type H = Op;`) has no
                    // size or value, so `*p` forms no place, as read / write refuse it.
                    s.fail("E0607",
                           "dereferencing needs a sized pointee; c opaque type '" +
                               opaque->second->name + "' has no size or value",
                           e->span);
                }
                e->is_place = true;
                e->mutable_place = e->args[0]->type.form == Type::Pointer;
                raw_value_check(*e);
                break;
            }
            if (e->args[0]->type.interface_reference()) {
                s.fail("E0102",
                       "an interface reference " + display(e->args[0]->type) +
                           " has no readable referent; call its methods",
                       e->span);
            }
            if (!e->args[0]->type.reference() && e->args[0]->type.form != Type::Owner) {
                s.fail("E0102", "dereferencing requires a safe reference", e->span);
            }
            if (e->args[0]->type.form == Type::Owner) {
                auto value = std::move(e->args[0]);
                dereference_one(value);
                e = std::move(value);
                break;
            }
            e->type = *e->args[0]->type.element;
            e->is_place = true;
            e->mutable_place =
                e->args[0]->type.form == Type::MutableReference && !through_shared(*e->args[0]);
            break;
        case Expr::Move:
            expression(e->args[0]);
            check_move(*e);
            break;
        case Expr::Null:
            if (!expected || expected->form != Type::Optional) {
                s.fail("E0102", "null requires an expected optional type", e->span);
            }
            e->type = *expected;
            break;
        case Expr::Present:
        case Expr::OptionalTest:
        case Expr::PointerMethod: // made from a checked Call / MethodCall, never re-checked
            if (e->text == "caller_location") {
                break;
            }
            throw std::logic_error("internal error: expression checked twice");
        case Expr::Integer:
            if (e->embed_pending) {
                // Only load_program reads embed files; a bare parse + check never does.
                s.fail("E0891",
                       e->literal == Expr::Literal::DirEntries
                           ? "@build::embed_dir directory not read here (no package load)"
                           : "@build::embed file not read here (no package load)",
                       e->span);
            }
            if (e->literal == Expr::Literal::Bytes) {
                // L4: `@build::embed` bytes are a static read-only `Slice<u8>` view.
                e->type = embed_bytes_type();
            } else if (e->literal == Expr::Literal::DirEntries) {
                // L4: `@build::embed_dir` entries are a static read-only
                // `Slice<(StringView, Slice<u8>)>` view.
                e->type = embed_dir_type(program, unit, e->span);
            } else if (e->literal == Expr::Literal::Text) {
                // A string literal is a static view: typed without importing StringView.
                e->type = StringViewType(program, s, e->span);
            } else if (e->literal == Expr::Literal::CText || e->literal == Expr::Literal::WText) {
                // R6a.9f: a C string literal is a static CStr / WStr, no import needed
                // (SA.5: the lang item struct, its leaf auto-loaded by the parser).
                e->type = LangItemType(
                    program, e->literal == Expr::Literal::CText ? LangItem::CStr : LangItem::WStr,
                    s, e->span);
            } else if (e->literal != Expr::Literal::Number) {
                // The lexer already checked the scalar (E0008 / E0009); `text` is its value.
                e->type = Type{e->literal == Expr::Literal::Char ? "char" : "u8"};
                e->constant = integer(*e, Type{"u32"});
            } else if (expected && expected->floating()) {
                e->type = *expected;
                e->floating_constant = floating(*e, e->type);
            } else {
                e->type = expected && expected->integer() ? *expected : Type{"i32"};
                e->constant = integer(*e, e->type);
            }
            break;
        case Expr::Float:
            e->type = expected && expected->floating() ? *expected : Type{"f64"};
            e->floating_constant = floating(*e, e->type);
            break;
        case Expr::Boolean:
            e->type = Type{"bool"};
            e->constant = e->text == "true";
            break;
        case Expr::Name: {
            refuse_capture(e->text, e->span);
            if (auto* closure = capturing_closure(e->text, e->span)) {
                inherit_target_features(*closure);
                closure_value(e, *closure, expected, callback_result);
                if (expected) {
                    coerce(e, *expected);
                }
                return;
            }
            if (variant_named(e->text, e->span, expected, e.get())) {
                e->kind = Expr::Variant;
                expression(e, expected);
                return;
            }
            if (associated_constant(*e)) {
                break;
            }
            if (auto* named = named_function_value(e->text, e->span)) {
                refuse_builtin_reference(*named, e->span);
                inherit_target_features(*named);
                if (named->closure) {
                    const ClosureContext ctx = ClosureContextOf(expected.ptr, callback_result.ptr);
                    const bool filled_params = FillClosureContext(s, current_function, *named, ctx, e->span);
                    infer_closure(*named, ctx.result ? ExpectedType(&*ctx.result) : ExpectedType{},
                                  filled_params);
                    if (named->async_function && !(expected && expected->fn_pointer()) &&
                        EnsureAsyncOperation(program, unit, s, *named).contains_borrow()) {
                        closure_value(e, *named, expected, callback_result);
                        if (expected) {
                            coerce(e, *expected);
                        }
                        return;
                    }
                    if (named->result.contains_borrow() && !named->borrow_source) {
                        ValidateClosureBorrowResult(s, *named, named->result);
                    }
                } else {
                    infer_closure(*named, expected && expected->fn_pointer()
                                              ? ExpectedType(expected->element.get())
                                              : callback_result);
                }
                // R4d d2: a named function as a value is its `fn(..)` pointer.
                if (e->type_args && !e->type_args_on_type && named->generics.empty()) {
                    s.fail("E0102", "'" + e->text + "' is not generic; drop the type arguments",
                           GenericNameSpan(s, *e));
                }
                // RF2.d.7 (Veyl): a non-capturing literal naming the enclosing fn's type params
                // (`fn(p: &mut Pass<B>) {..}`) is that fn's own instance, `$closure<N><B..>`,
                // as a capturing one is (D755); each instance of the fn substitutes it.
                if (!e->type_args && parametric_closure(*named)) {
                    TypeArguments args;
                    for (const auto& g : named->generics) {
                        args.push_back({Type{g.name}, nullptr, e->span});
                    }
                    e->type_args = std::make_shared<const TypeArguments>(std::move(args));
                }
                if (!e->type_args && !e->type_args_on_type && !named->generics.empty() &&
                    !named->closure && !parametric_closure(*named) && expected) {
                    const Type* sig = nullptr;
                    if (expected->fn_pointer()) {
                        sig = &*expected;
                    } else if ((expected->reference() || expected->form == Type::Owner) &&
                               expected->element && expected->element->fn_interface()) {
                        sig = expected->element.get();
                    }
                    if (sig && sig->params && sig->element &&
                        sig->params->size() == named->parameters.size()) {
                        Bindings bound(named->generics.size());
                        bool matched = true;
                        for (size_t i = 0; i < named->parameters.size() && matched; ++i) {
                            matched =
                                unify(*named, named->parameters[i].type, (*sig->params)[i], bound);
                        }
                        if (matched) {
                            matched = unify(*named, named->result, *sig->element, bound);
                        }
                        if (matched && std::ranges::all_of(
                                           bound, [](const auto& b) { return b.has_value(); })) {
                            TypeArguments args;
                            args.reserve(bound.size());
                            for (const auto& b : bound) {
                                Type arg = *b;
                                args.push_back({std::move(arg), nullptr, e->span, true});
                            }
                            e->type_args = std::make_shared<const TypeArguments>(std::move(args));
                        }
                    }
                }
                const bool instance = e->type_args && !named->generics.empty();
                e->type = instance ? generic_function_value(e, *named)
                                   : function_pointer_of(*named, e->span);
                links_.IndexCall(*e, *named, false);
                if (const auto info = FindDeprecation(named->annotations)) {
                    EmitDeprecationWarning(program, unit, s, e->span, named->name, *info, named);
                }
                // A generic instance keeps the link name generic_call recorded; inside a
                // generic body none is recorded and the clone substitutes it.
                if (!instance || e->link_name.empty()) {
                    e->link_name = named->link_name;
                }
                e->symbol = -1;
                e->dyn_slot = Expr::fn_pointer_slot;
                e->is_place = false;
                e->mutable_place = false;
                break;
            }
            {
                // `m::C.x.y` (PF1.c debt): the parser folds the dots into the name; a qualified
                // constant / static has no dotted member, so check it as `(m::C).x.y`.
                if (const auto dot = qualified_value_end(e->text); dot != std::string::npos) {
                    std::vector<std::string> fields;
                    for (auto begin = dot + 1;;) {
                        const auto next = e->text.find('.', begin);
                        fields.push_back(e->text.substr(begin, next - begin));
                        if (next == std::string::npos) {
                            break;
                        }
                        begin = next + 1;
                    }
                    e->text.resize(dot);
                    for (auto& name : fields) {
                        auto member = make_expr();
                        member->kind = Expr::Member;
                        member->text = std::move(name);
                        member->span = e->span;
                        member->args.push_back(std::move(e));
                        e = std::move(member);
                    }
                    expression(e, expected);
                    return;
                }
            }
            if (!scopes.HasLocalRoot(e->text) && !e->type_args) {
                if (const GenericParam* p = ConstParameter(program, e->text)) {
                    e->type = *p->const_type;
                    e->symbol = -1;
                    e->constant.reset();
                    e->floating_constant.reset();
                    e->link_name.clear();
                    e->is_place = false;
                    e->mutable_place = false;
                    if (IsConstArgument(p->type)) {
                        e->constant = const_argument_value(p->type);
                    }
                    break;
                }
            }
            const auto& b = lookup(e->text, e->span);
            if (b.foreign && unsafe_depth == 0) {
                // Spec 14: C may alias or synchronize on it; reads and writes are unsafe.
                const auto message =
                    "access to C storage '" + e->text + "' requires an `unsafe { }` block";
                if (borrowed_root == e.get()) {
                    diagnostic_rules::fail(s, diagnostic_rules::foreign_borrow, e->span, message,
                                           "borrow-c-storage",
                                           "Even in an unsafe block, C storage cannot supply a "
                                           "safe reference or view.",
                                           e->text);
                }
                diagnostic_rules::fail(s, diagnostic_rules::missing_storage_unsafe, e->span,
                                       message, "access-c-storage",
                                       "Verify the lifetime, aliasing and synchronization "
                                       "requirements of the C storage.",
                                       e->text);
            }
            links_.IndexName(*e);
            if (b.view) {
                view_constant_use(*e, *b.view);
                break;
            }
            if (b.composite) {
                e = composite_use(*b.composite->expr, e->span);
                break;
            }
            if (const_for_symbols.contains(b.id) && !allow_meta_receiver) {
                const ConstForHandle h = const_for_symbols.at(b.id);
                const char* kind_name = h == ConstForHandle::Variant  ? "Variant"
                                        : h == ConstForHandle::Method ? "Method"
                                                                      : "Field";
                s.fail("E0805",
                       std::string("compile-time descriptor '") + e->text +
                           "' cannot leave `const for` (call `meta::" + kind_name +
                           "` methods directly on it)",
                       e->span);
            }
            if (async_let_polls.contains(b.id) && !allow_async_let_await) {
                s.fail("E0102",
                       "`async let` binding '" + e->text + "' can only be consumed with `await " +
                           e->text + "`",
                       e->span);
            }
            e->type = b.type;
            e->symbol = b.id;
            e->constant = b.constant;
            e->floating_constant = b.floating_constant;
            e->link_name = b.link_name;
            e->is_place = true;
            e->mutable_place = b.mut;
            break;
        }
        case Expr::Initializer: {
            if (e->text == "$tuple") {
                const Structure* want = expected ? TupleStructure(program, *expected) : nullptr;
                if (want && want->fields.size() != e->args.size()) {
                    s.fail("E0102",
                           "tuple literal has " + std::to_string(e->args.size()) +
                               " elements; expected " + std::to_string(want->fields.size()),
                           e->span);
                }
                std::vector<Type> elements;
                elements.reserve(e->args.size());
                e->field_indices.reserve(e->args.size());
                for (size_t i = 0; i < e->args.size(); ++i) {
                    const std::optional<Type> elem_expected =
                        want ? std::optional<Type>{want->fields[i].type} : std::nullopt;
                    expression(e->args[i], elem_expected);
                    if (e->args[i]->type.name == "void") {
                        s.fail("E0102", "tuple elements must be value types", e->args[i]->span);
                    }
                    elements.push_back(e->args[i]->type);
                    e->field_indices.push_back(i);
                }
                e->type = MakeTuple(program, &unit, std::move(elements), e->span);
                break;
            }
            std::vector<bool> checked;
            auto inferred = infer_literal(e, expected, checked);
            if (!inferred && variant_named(e->text, e->span, expected, e.get())) {
                e->kind = Expr::Variant;
                expression(e, expected);
                return;
            }
            if (inferred) {
                e->type = std::move(*inferred);
            } else if (!e->text.empty()) {
                e->type = literal_type(*e, expected);
            } else if (expected) {
                e->type = *expected;
            } else {
                s.fail("E0102", "unnamed initializer requires an expected nominal struct type",
                       e->span);
            }
            auto found = program.structures->find(e->type.name);
            if (found == program.structures->end()) {
                s.fail("E0102", "initializer requires a nominal struct type", e->span);
            }
            const auto& structure = *found->second;
            if (structure.tuple) {
                s.fail("E0102",
                       "tuple type '" + display_type(e->type) +
                           "' cannot be initialized with '{ ... }'; use '(a, b)'",
                       e->span);
            }
            if (e->text.empty() || (!e->type_args && structure.instance_of)) {
                const Structure& base = structure.instance_of ? *structure.instance_of : structure;
                if (const auto info = FindDeprecation(base.annotations)) {
                    EmitDeprecationWarning(program, unit, s, e->span, base.name, *info, &base);
                }
            }
            links_.IndexInitializer(*e);
            std::set<size_t> seen;
            for (size_t i = 0; i < e->args.size(); ++i) {
                ProbeInitializer(program, unit, *e, i);
                auto [f, index] = field(e->type, e->field_names[i], e->args[i]->span);
                if (!seen.insert(index).second) {
                    s.fail("E0101", "duplicate initializer field '" + f->name + "'",
                           e->args[i]->span);
                }
                {
                    Span fspan = IdentifierBefore(s.text, e->args[i]->span.start, ':');
                    if (fspan.end <= fspan.start) {
                        fspan = e->args[i]->span;
                    }
                    WarnFieldDeprecated(program, unit, s, structure, index, fspan);
                }
                e->field_indices.push_back(index);
                if (i < checked.size() && checked[i]) {
                    coerce(e->args[i], f->type);
                } else {
                    expression(e->args[i], f->type);
                }
                if (!structure.c_union) {
                    bit_constant(layout::BitWidth(*f), f->type, *e->args[i]); // L18
                }
            }
            if (structure.c_union) {
                // Spec section 15: a `c union` initializer names exactly one member (safe).
                if (e->args.size() != 1) {
                    s.fail("E0103",
                           "c union initializer must name exactly one member, got " +
                               std::to_string(e->args.size()),
                           e->span);
                }
                break;
            }
            for (size_t i = 0; i < structure.fields.size(); ++i) {
                if (seen.contains(i)) {
                    continue;
                }
                if (auto value = field_default(structure, i, e->span)) {
                    e->field_names.push_back(structure.fields[i].name);
                    e->field_indices.push_back(i);
                    e->args.push_back(std::move(value));
                    continue;
                }
                s.fail("E0103",
                       "missing required initializer field '" + structure.fields[i].name + "'" +
                           (e->rest_defaults ? " (`..` fills only fields with a default)" : ""),
                       e->span);
            }
            break;
        }
        case Expr::Member: {
            {
                PlaceMark base{place_operands, e->args[0].get()};
                expression(e->args[0]);
            }
            member_of_checked_base(e);
            break;
        }
        case Expr::Call:
        case Expr::MethodCall: {
            // D671: a deferred const item's layout query folds like in a body.
            if (constant_initializer && e->kind == Expr::Call &&
                ((LayoutQueryName(program, unit, *e) && memory_intrinsic(e)) ||
                 (meta_builtin_name(e->text) == "has_hidden" && meta_builtin(e)))) {
                break;
            }
            if (e->kind == Expr::Call && int_method(e)) {
                break; // H7.1 `T.from_be(v)` / `T.from_le_bytes(b)` ..
            }
            if (e->kind == Expr::Call && simd_method(e)) {
                break; // H7.3 `f32x4.splat(x)` / `f32x4.from_array(a)`
            }
            if (constant_initializer && int_constant_call(e)) {
                break; // H7.1 `K.count_ones()` in a const initializer folds
            }
            if (constant_initializer) {
                // Signatures are not resolved yet while constants are checked: resolve the
                // callee name only, so unknown functions keep E0100.
                if (e->kind == Expr::Call && !scopes.HasLocalRoot(e->text) &&
                    !find_function(e->text, e->span)) {
                    FailLookup(program, unit, e->text, e->span, MissingLookup::kFunction);
                }
                s.fail("E0901",
                       "constant requires a scalar constant expression; function evaluation is "
                       "not implemented",
                       e->span);
            }
            if (char_from_u32(*e)) {
                // The one checked u32 -> char entry (D535): a Cast to char?, null when the value
                // is a surrogate or above 0x10FFFF.
                if (e->args.size() != 1) {
                    s.fail("E0127", "char.from_u32 takes one u32", e->span);
                }
                expression(e->args[0], Type{"u32"});
                if (const auto& value = e->args[0]->constant;
                    value && (*value > 0x10ffff || (*value >= 0xd800 && *value <= 0xdfff))) {
                    s.fail("E0501", "constant is not a Unicode scalar value", e->span);
                }
                e->kind = Expr::Cast;
                e->text.clear();
                e->type = Type::compose(Type::Optional, Type{"char"});
                e->cast_type = e->type;
                break;
            }
            if (retype_primitive(*e)) {
                // D556 / D687: unsafe retype. The caller promises `bytes` is UTF-8 (std's
                // `utf8::view` validates first); the StringView
                // shares the slice's {ptr, len}, so lowering is the identity Cast `bytes()` uses.
                if (unsafe_depth == 0) {
                    diagnostic_rules::require_unsafe(
                        s, "StringView.from_utf8_unchecked requires an `unsafe { }` block",
                        e->span);
                }
                if (e->args.size() != 1) {
                    s.fail("E0127", "StringView.from_utf8_unchecked takes one Slice<u8>", e->span);
                }
                expression(e->args[0], Type::compose(Type::SharedReference,
                                                     Type::array(Type{"u8"}, Type::unsized)));
                e->kind = Expr::Cast;
                e->text.clear();
                e->type = StringViewType(program, s, e->span);
                e->cast_type = e->type;
                // D776: the view keeps the slice's bytes and its loans (src/borrow/evaluate.cc).
                break;
            }
            if (e->kind == Expr::Call &&
                (memory_intrinsic(e, expected) || atomic_fence(e) || vendor_intrinsic(e) ||
                 fast_math_call(e) || meta_builtin(e))) {
                break;
            }
            if (e->kind == Expr::Call && e->text == "static_assert" && !scopes.HasLocalRoot(e->text)) {
                // D670: a module item or block statement only, never a value.
                if (e.get() != assert_statement) {
                    s.fail("E0102",
                           "static_assert is a module item or block statement, not an expression",
                           e->span);
                }
                // c-raw-mem-ed4: keep the folded condition for LSP hover; lowering reads only
                // the `true` constant.
                static_assertion(e, true);
                break;
            }
            if (e->kind == Expr::Call && e->text == "assert" && !scopes.HasLocalRoot(e->text) &&
                !functions.contains("assert")) {
                assertion(e);
                break;
            }
            if (raw_view_call(*e)) {
                raw_view(e);
                break;
            }
            if (e->kind == Expr::Call) {
                refuse_capture(e->text, e->span);
            }
            if (e->kind == Expr::Call && e->args.empty() && constant_receiver(e->text)) {
                const auto dot = e->text.find_last_of('.');
                auto object = make_expr();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->module_segments = e->module_segments; // RF1.j `vk::E.V.raw()`
                e->module_segments = 0;
                object->span = e->span;
                e->text = e->text.substr(dot + 1);
                e->kind = Expr::MethodCall;
                e->args.insert(e->args.begin(), std::move(object));
            }
            if (e->kind == Expr::Call && scopes.HasLocalRoot(e->text) &&
                e->text.find('.') != std::string::npos) {
                auto dot = e->text.find_last_of('.');
                auto object = make_expr();
                object->kind = Expr::Name;
                object->text = e->text.substr(0, dot);
                object->span = e->span;
                invalidate_hint(e.get());
                e->text = e->text.substr(dot + 1);
                e->kind = Expr::MethodCall;
                e->args.insert(e->args.begin(), std::move(object));
            }
            if (distinct_conversion(e)) {
                break;
            }
            if (backed_enum_eq_method(e)) {
                break;
            }
            if (int_method(e)) {
                break; // H7.1 integer bit / byte methods
            }
            if (float_method(e)) {
                break; // H7.7 f32 / f64 math methods
            }
            if (simd_method(e)) {
                break; // H7.3 Simd lane methods
            }
            if (fn_pointer_call(e)) {
                break;
            }
            bool instance = e->kind == Expr::MethodCall;
            // A local with this name shadows the module function, but is not callable.
            for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
                if (!instance && i->contains(e->text)) {
                    s.fail("E0102", "binding '" + e->text + "' is not callable", e->span);
                }
            }
            if (instance && (e->text == "as_ptr" || e->text == "as_mut_ptr")) {
                // H2.2c (D573): a view's data pointer, safe (no access). Slices only; an
                // array's first element is `&raw a[0]`.
                if (auto receiver_type = hint(e->args[0]);
                    receiver_type && receiver_type->slice()) {
                    const bool mut = e->text == "as_mut_ptr";
                    if (mut && receiver_type->form != Type::MutableReference) {
                        s.fail("E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()", e->span);
                    }
                    if (e->args.size() != 1 || e->type_args) {
                        s.fail("E0127", e->text + "() takes no arguments", e->span);
                    }
                    array_base(e->args[0]);
                    e->kind = Expr::PointerMethod;
                    e->type = Type::compose(mut ? Type::Pointer : Type::ConstPointer,
                                            *receiver_type->element->element);
                    e->is_place = false;
                    break;
                }
            }
            if (instance && atomic_method(e)) {
                break;
            }
            if (instance && pointer_method_info(e->text)) {
                if (auto receiver_type = hint(e->args[0]);
                    receiver_type && receiver_type->pointer()) {
                    pointer_method(e);
                    break;
                }
            }
            Function* function = nullptr;
            const auto builtin =
                instance ? array_method(hint(e->args[0]).value_or(Type{}), e->text) : std::nullopt;
            if (builtin && e->type_args) {
                s.fail("E0127", "'" + e->text + "' is not generic; drop the type arguments",
                       e->span);
            }
            if (builtin && e->text == "slice") {
                // L1 (D-C205): one way to slice; the method is gone, no compat.
                s.fail("E0102", "arrays and views have no method 'slice'; slice with `xs[a..b]`",
                       e->span);
            }
            if (builtin && (e->text == "bytes" || e->text == "byte_len")) {
                // A StringView accessor: a Cast node (no new node kind), lowered as the view
                // itself (`bytes`) or its length field (`byte_len`).
                if (e->args.size() != 1) {
                    s.fail("E0127", e->text + "() takes no arguments", e->span);
                }
                expression(e->args[0]);
                dereference(e->args[0]);
                e->kind = Expr::Cast;
                e->type = *builtin;
                break;
            }
            if (builtin) {
                if (e->args.size() != 1) {
                    s.fail("E0127", "len() takes no arguments", e->span);
                }
                array_base(e->args[0]);
                e->kind = Expr::Length;
                e->type = Type{"usize"};
                break;
            }
            const auto operator_method = operator_methods.find(e.get());
            const bool from_operator = operator_method != operator_methods.end();
            if (from_operator) {
                function = operator_method->second; // c7: the operand types chose it
                // A scalar receiver (`2.0 * v`, D735) types an untyped literal left operand;
                // so does a flag set (`.a | .b`, L-6 D1045).
                const Type& self = function->parameters[0].type;
                const auto flag = flag_receivers.find(e.get());
                expression(e->args[0],
                           flag != flag_receivers.end() ? std::optional<Type>{flag->second}
                           : self.form == Type::Named && self.numeric() ? std::optional<Type>{self}
                                                                        : std::optional<Type>{});
            } else if (instance) {
                {
                    struct MetaRecvGuard {
                        bool& flag;
                        bool prev;
                        ~MetaRecvGuard() {
                            flag = prev;
                        }
                    } guard{allow_meta_receiver, allow_meta_receiver};
                    allow_meta_receiver = true;
                    expression(e->args[0]);
                }
                // R9: a reference to an interface reference (`if let r = &mut self.hook` over
                // `(&mut I)?`) calls through the inner one: read it in place, no move.
                while (e->args[0]->type.reference() && e->args[0]->type.element &&
                       (e->args[0]->type.element->interface_reference() ||
                        is_owned_interface_type(*e->args[0]->type.element))) {
                    auto deref = make_expr();
                    deref->kind = Expr::Dereference;
                    deref->span = e->args[0]->span;
                    deref->type = *e->args[0]->type.element;
                    deref->is_place = true;
                    deref->mutable_place = e->args[0]->type.form == Type::MutableReference &&
                                           !through_shared(*e->args[0]);
                    deref->args.push_back(std::move(e->args[0]));
                    e->args[0] = std::move(deref);
                }
                const Field* callee = nullptr;
                for (size_t deref_steps = 0;; ++deref_steps) {
                    if (deref_steps > 0) {
                        if (e->text == "as_ptr" || e->text == "as_mut_ptr") {
                            if (e->args[0]->type.slice()) {
                                const bool mut = e->text == "as_mut_ptr";
                                if (mut && e->args[0]->type.form != Type::MutableReference) {
                                    s.fail("E0102",
                                           "as_mut_ptr() needs a SliceMut<T>; use as_ptr()",
                                           e->span);
                                }
                                if (e->args.size() != 1 || e->type_args) {
                                    s.fail("E0127", e->text + "() takes no arguments", e->span);
                                }
                                array_place(e->args[0]);
                                e->kind = Expr::PointerMethod;
                                e->type = Type::compose(mut ? Type::Pointer : Type::ConstPointer,
                                                        *e->args[0]->type.element->element);
                                e->is_place = false;
                                break;
                            }
                        }
                        if (const auto post_builtin = array_method(e->args[0]->type, e->text)) {
                            if (e->type_args) {
                                s.fail("E0127",
                                       "'" + e->text + "' is not generic; drop the type arguments",
                                       e->span);
                            }
                            if (e->text == "bytes" || e->text == "byte_len") {
                                if (e->args.size() != 1) {
                                    s.fail("E0127", e->text + "() takes no arguments", e->span);
                                }
                                dereference(e->args[0]);
                                e->kind = Expr::Cast;
                                e->type = *post_builtin;
                                break;
                            }
                            if (e->text == "len") {
                                if (e->args.size() != 1) {
                                    s.fail("E0127", "len() takes no arguments", e->span);
                                }
                                array_place(e->args[0]);
                                e->kind = Expr::Length;
                                e->type = Type{"usize"};
                                break;
                            }
                        }
                    }
                    if (is_owned_interface_type(e->args[0]->type) && !e->args[0]->type.owned_closure()) {
                        const bool mut_recv = !e->args[0]->is_place || e->args[0]->mutable_place ||
                                              index_places.contains(e->args[0].get());
                        const Type recv_ref =
                            Type::compose(mut_recv ? Type::MutableReference : Type::SharedReference,
                                          *e->args[0]->type.element);
                        function = dyn_method(recv_ref, e->text, e->span);
                        break;
                    }
                    function = method_or_field(e->args[0]->type, e->text, e->span, &callee, false);
                    if (function || callee) {
                        break;
                    }
                    if (deref_steps >= max_deref_steps) {
                        s.fail("E0102",
                               "deref recursion limit (" + std::to_string(max_deref_steps) +
                                   ") reached while looking up method '" + e->text + "'",
                               e->span);
                    }
                    if (!try_deref_step(e->args[0], e->span) &&
                        !try_raw_pointer_deref_step(e->args[0], e->span,
                                                    "method call '" + e->text + "'")) {
                        function =
                            method_or_field(e->args[0]->type, e->text, e->span, &callee, true);
                        break;
                    }
                }
                if (!function && !callee && e->kind != Expr::MethodCall) {
                    break;
                }
                if (callee) {
                    // CI.3 (D-CI3-2): no method `f`, a fn-pointer field `f`: `v.f(x)` is
                    // `(v.f)(x)` with the same checks (E0830 unsafe for C, arity, types).
                    auto member = make_expr();
                    member->kind = Expr::Member;
                    member->text = e->text;
                    member->span = e->span;
                    member->args.push_back(std::move(e->args[0]));
                    member_of_checked_base(member);
                    e->args[0] = std::move(member);
                    e->kind = Expr::Call;
                    e->text.clear();
                    fn_pointer_call(e, true);
                    break;
                }
                if (function && !function->receiver) {
                    s.fail("E0102", "a factory/static method requires a type-qualified call",
                           e->span);
                }
            } else {
                function = find_function(e->text, e->span);
                if (const auto* param = static_bound_param(e->text);
                    param && function && function->link_name.starts_with("crux_bound$")) {
                    e->cast_type = param->type; // R4-1: lowering picks T's fn per instance
                }
            }
            if (!function) {
                if (instance) {
                    ProbeMember(program, unit, e->args[0]->type, e->text);
                } else {
                    ProbeName(program, unit, scopes, symbols_, e->text);
                }
                FailLookup(program, unit, e->text, e->span, MissingLookup::kFunction);
            }
            const bool is_meta_std = program.builtin_family(*function) == BuiltinFamily::Meta;
            const bool meta_field_builtin = is_meta_std && function->name.starts_with("Field.");
            const bool meta_variant_builtin = is_meta_std && function->name.starts_with("Variant.");
            const bool meta_method_builtin = is_meta_std && function->name.starts_with("Method.");
            const bool meta_type_builtin = is_meta_std && function->name.starts_with("Type.");
            if (instance && !e->args.empty() && e->args[0]->kind == Expr::Name &&
                const_for_symbols.contains(e->args[0]->symbol)) {
                const ConstForHandle handle_kind = const_for_symbols.at(e->args[0]->symbol);
                if (handle_kind == ConstForHandle::Variant) {
                    if (!meta_variant_builtin) {
                        s.fail("E0805",
                               "only `meta::Variant` methods may be called on a `meta::variants` "
                               "loop handle",
                               e->span);
                    }
                    if (function->name == "Variant.fields") {
                        s.fail("E0805",
                               "'v.fields()' can only appear as the iterable of a `const for` "
                               "statement",
                               e->span);
                    }
                } else if (handle_kind == ConstForHandle::Method) {
                    if (!meta_method_builtin) {
                        s.fail("E0805",
                               "only `meta::Method` methods may be called on a `meta::methods` "
                               "loop handle",
                               e->span);
                    }
                    if (function->name == "Method.match_fn0" ||
                        function->name == "Method.match_fn1" ||
                        function->name == "Method.match_fn2") {
                        s.fail("E0805",
                               "'m.match_fn*()' can only appear as the iterable of a `const for` "
                               "statement",
                               e->span);
                    }
                } else {
                    if (!meta_field_builtin) {
                        s.fail("E0805",
                               "only `meta::Field` methods may be called on a `const for` loop "
                               "handle",
                               e->span);
                    }
                    const bool is_in_variant = function->name == "Field.get_in" ||
                                               function->name == "Field.get_mut_in" ||
                                               function->name == "Field.get_if_in" ||
                                               function->name == "Field.get_mut_if_in";
                    const bool is_struct_place =
                        function->name == "Field.get" || function->name == "Field.get_mut" ||
                        function->name == "Field.get_if" || function->name == "Field.get_mut_if" ||
                        function->name == "Field.offset";
                    if (handle_kind == ConstForHandle::StructField && is_in_variant) {
                        s.fail("E0805",
                               "`meta::" + function->name +
                                   "` is only valid on enum variant payload fields; use `get` / "
                                   "`get_mut` for struct fields",
                               e->span);
                    }
                    if (handle_kind == ConstForHandle::VariantField && is_struct_place) {
                        s.fail("E0805",
                               "`meta::" + function->name +
                                   "` is only valid on struct fields; use `get_in` / `get_mut_in` "
                                   "for enum variant payload fields",
                               e->span);
                    }
                }
            }
            if (meta_field_builtin) {
                if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                    !const_for_symbols.contains(e->args[0]->symbol) ||
                    (const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::StructField &&
                     const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::VariantField)) {
                    s.fail("E0805",
                           "`meta::Field` methods must be called directly on the `const for` loop "
                           "handle",
                           e->span);
                }
            } else if (meta_variant_builtin) {
                if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                    !const_for_symbols.contains(e->args[0]->symbol) ||
                    const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::Variant) {
                    s.fail(
                        "E0805",
                        "`meta::Variant` methods must be called directly on the `const for` loop "
                        "handle",
                        e->span);
                }
            } else if (meta_method_builtin) {
                if (!instance || e->args.empty() || e->args[0]->kind != Expr::Name ||
                    !const_for_symbols.contains(e->args[0]->symbol) ||
                    const_for_symbols.at(e->args[0]->symbol) != ConstForHandle::Method) {
                    s.fail("E0805",
                           "`meta::Method` methods must be called directly on the `const for` loop "
                           "handle",
                           e->span);
                }
            } else if (meta_type_builtin) {
                // `Type.{annotation,has,name}` are `@runtime::builtin` methods handled inline.
            } else {
                refuse_builtin_reference(*function, e->span);
            }
            links_.IndexCall(*e, *function, instance);
            auto& f = *function;
            if (const auto info = FindDeprecation(f.annotations)) {
                Span use_span = e->span;
                if (instance && !e->args.empty() && e->args[0]->span.end < e->span.end) {
                    const Span m = MemberAfter(s.text, e->args[0]->span.end);
                    if (m.end > m.start) {
                        use_span = m;
                    }
                } else if (!instance && f.method_type && e->type_args && e->type_args_on_type) {
                    const Span m = links_.OnTypeMember(e->span, f.name.substr(f.name.rfind('.') + 1));
                    if (m.end > m.start) {
                        use_span = m;
                    }
                }
                EmitDeprecationWarning(program, unit, s, use_span, f.name, *info, &f);
            }
            if (f.unsafe_function && unsafe_depth == 0) {
                diagnostic_rules::require_unsafe(
                    s,
                    "call to unsafe function '" + e->text +
                        "' requires an `unsafe { }` block (the caller upholds its contract)",
                    e->span);
            }
            target_feature_use(f, e->span, "call to");
            e->link_name = f.link_name;
            e->dyn_interface = f.dyn_interface;
            e->dyn_slot = f.dyn_slot;
            e->bound_interface = f.bound_interface;
            e->bound_arguments = f.bound_arguments;
            e->borrow_source = f.borrow_source;
            e->borrow_field = f.borrow_field;
            e->borrow_carried = f.borrow_carried;
            e->borrow_sources_more = f.borrow_sources_more;
            e->fresh_loan = f.fresh_loan;
            e->carried_view = f.carried_view;
            e->store_into = f.store_into;
            e->store_result = f.store_result;
            e->scoped_spawn = f.scoped_spawn;
            if (!f.parameters.empty() && f.parameters.back().params &&
                e->args.size() + 1 >= f.parameters.size()) {
                params_arguments(e, f);
            } else if (!f.parameters.empty() &&
                       program.is_lang_item(LangItem::Caller, f.parameters.back().type) &&
                       e->args.size() + 1 == f.parameters.size()) {
                e->args.push_back(make_caller(e->span, f.parameters.back().type));
            }
            if (f.c_variadic && e->args.size() > f.parameters.size()) {
                // H9.1a (spec 14): the fixed arguments as usual, the rest by E0870.
                for (size_t i = 0; i < f.parameters.size(); ++i) {
                    site_expression(e->args[i], f.parameters[i].type, &f, i);
                }
                for (size_t i = f.parameters.size(); i < e->args.size(); ++i) {
                    variadic_argument(e->args[i]);
                }
                e->type = f.result;
                e->kind = Expr::Call;
                e->terminates = f.never_result;
                break;
            }
            if (e->args.size() != f.parameters.size()) {
                probe_arguments(e, instance);
                s.fail("E0102",
                       "wrong argument count for '" + e->text + "'" +
                           (f.c_variadic
                                ? " (expected at least " + std::to_string(f.parameters.size()) + ")"
                                : std::string()),
                       e->span);
            }
            Type result_type = f.result;
            if (e->type_args && f.generics.empty()) {
                s.fail("E0102", "'" + e->text + "' is not generic; drop the type arguments",
                       GenericNameSpan(s, *e));
            }
            if (!f.generics.empty()) {
                // D115: the body checked once at its definition; the call binds each type
                // parameter (explicit, expected type, arguments) and checks its bounds.
                const bool outer_operator = generic_operator;
                generic_operator = from_operator;
                result_type = generic_call(e, f, expected, instance);
                generic_operator = outer_operator;
                if (meta_field_builtin && (f.name == "Field.annotation" || f.name == "Field.has") &&
                    e->instance_call && e->instance_call->args.size() >= 3) {
                    validate_meta_annotation_type(e->instance_call->args[2], e->span);
                }
                if (meta_variant_builtin &&
                    (f.name == "Variant.annotation" || f.name == "Variant.has") &&
                    e->instance_call && e->instance_call->args.size() >= 2) {
                    validate_meta_annotation_type(e->instance_call->args[1], e->span);
                }
                if (meta_method_builtin &&
                    (f.name == "Method.annotation" || f.name == "Method.has") && e->instance_call &&
                    e->instance_call->args.size() >= 2) {
                    validate_meta_annotation_type(e->instance_call->args[1], e->span);
                }
                if (meta_method_builtin && f.name == "Method.as_fn" && e->instance_call &&
                    e->instance_call->args.size() >= 2) {
                    const Type& f_arg = e->instance_call->args[1];
                    if (!TypeMentionsParameter(f_arg) && f_arg.form != Type::FnPointer) {
                        s.fail("E0102",
                               "`meta::Method.as_fn<F>()` requires a function pointer type "
                               "`fn(..): R`",
                               e->span);
                    }
                }
                if (meta_type_builtin && (f.name == "Type.annotation" || f.name == "Type.has") &&
                    e->instance_call && e->instance_call->args.size() >= 2) {
                    validate_meta_annotation_type(e->instance_call->args[1], e->span);
                }
                const auto role = program.reflect_role(*function);
                if (e->instance_call && e->instance_call->args.size() >= 2 &&
                    (role == ReflectRole::Annotation || role == ReflectRole::VariantAnnotation ||
                     role == ReflectRole::Has)) {
                    if (role == ReflectRole::VariantAnnotation) {
                        const Type& enum_arg = e->instance_call->args[0];
                        if (!TypeMentionsParameter(enum_arg) &&
                            !is_meta_enum(program, enum_arg)) {
                            s.fail("E0102",
                                   "type " + display_type(enum_arg) +
                                       " is not an enum (expected an `enum`)",
                                   e->span);
                        }
                    }
                    validate_meta_annotation_type(e->instance_call->args[1], e->span);
                }
                // R8.3 (S1): the closure literal `thread::scope` runs is a scope body (a closure
                // value from elsewhere is not: it may run under another scope). R8.7: the body is
                // the last argument (`Pool.scope` has the pool first).
                if (f.scope_entry && !e->args.empty() &&
                    e->args.back()->kind == Expr::Initializer &&
                    e->args.back()->type.form == Type::Named) {
                    if (const auto env = program.structures->find(e->args.back()->type.name.str());
                        env != program.structures->end() && env->second->closure) {
                        auto& closure = *env->second->closure;
                        const size_t expected_params =
                            (!closure.parameters.empty() && closure.parameters[0].name == "$env")
                                ? 2
                                : 1;
                        if (closure.parameters.size() == expected_params &&
                            closure.parameters.back().type.form == Type::SharedReference &&
                            closure.parameters.back().type.element &&
                            closure.parameters.back().type.element->form == Type::Named) {
                            closure.scope_body = true;
                        }
                    }
                }
            } else {
                for (size_t i = 0; i < e->args.size(); ++i) {
                    if (instance && i == 0) {
                        receiver(e->args[i], f.parameters[i].type);
                    } else if (from_operator && f.parameters[i].type.reference()) {
                        // `a == b` passes `b` as `&b` (ops::Eq takes `other: &Self`).
                        // An already borrowed `b: &V` takes no pointee hint.
                        if (const auto given = hint(e->args[i]); given && given->reference()) {
                            expression(e->args[i]);
                        } else {
                            expression(e->args[i], *f.parameters[i].type.element);
                        }
                        receiver(e->args[i], f.parameters[i].type);
                    } else {
                        site_expression(e->args[i], f.parameters[i].type, &f, i);
                    }
                }
            }
            if (unsafe_depth == 0 && e->args.size() > 1 && !f.parameters.empty() &&
                f.parameters[0].name == "self") {
                // D589: a safe write of a Linear value into a never-dropped Uninit would be a
                // safe forget (D584). Checked on the resolved function, so the method form
                // (`u.write(v)`) and the path form (`Uninit<T>.write(&mut u, v)`) both hit it.
                // SA.6 slice 3: keyed on the receiver's never-drop marker (the Uninit lang
                // item) and a by-value Linear argument, not on the name `Uninit.write`.
                const Type* base = &e->args[0]->type;
                while (base->reference() || base->form == Type::Owner) {
                    base = base->element.get();
                }
                bool stores_linear = false;
                if (base->traits && base->traits->never_drops) {
                    std::optional<std::unordered_set<std::string_view>> seen;
                    stores_linear =
                        std::any_of(e->args.begin() + 1, e->args.end(), [&](const E& arg) {
                            return !arg->type.reference() && (holds_linear(arg->type, seen) ||
                                                              arg->type.contains_released_linear());
                        });
                }
                if (stores_linear) {
                    std::string message = "'";
                    message += f.name;
                    message += "' of a value that may hold a Linear value requires an "
                               "`unsafe { }` block (the ";
                    message += "Uninit never drops it; assume_init must take it out)";
                    diagnostic_rules::require_unsafe(s, message, e->span);
                }
            }
            if (!f.async_function && result_type.form == Type::Result &&
                !program.enumerations->contains(result_type.name)) {
                result_type = ResolveResultShape(program, unit, result_type, e->span);
            }
            e->type = !f.async_function ? result_type
                      : f.generics.empty() || !e->instance_call
                          ? EnsureAsyncOperation(program, unit, s, f)
                          : InstantiateAsyncOperation(program, unit, s, f, e->instance_call->args, e->span);
            e->kind = Expr::Call;
            // H2.1d: a call to a `never` fn has no value (void) and ends reachability.
            e->terminates = f.never_result;
            if (meta_type_builtin && !e->args.empty()) {
                const auto recv = program.structures->find(e->args[0]->type.name.str());
                if (recv != program.structures->end() && !recv->second->instance_args.empty()) {
                    const Type& target = recv->second->instance_args[0];
                    if (f.name == "Type.name" && !TypeMentionsParameter(target)) {
                        fold_meta_type_query(e, f.name, target, nullptr);
                    } else if ((f.name == "Type.annotation" || f.name == "Type.has") &&
                               e->instance_call && e->instance_call->args.size() >= 2) {
                        const Type& ann = e->instance_call->args[1];
                        if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann) &&
                            user_annotations_checked) {
                            fold_meta_type_query(e, f.name, target, &ann);
                        }
                    }
                }
            }
            break;
        }
        case Expr::Cast: {
            expression(e->args[0]);
            e->type = ResolveLocalType(program, unit, scopes, e->cast_type, e->span);
            {
                // R6a.7 slice 3 (spec 14): no unchecked `as` into or out of a c enum, nor from
                // one into a closed enum: E.from_raw(v) / e.raw() (+ a validating match).
                const auto* from = DistinctStructure(program, e->args[0]->type);
                const auto* to = DistinctStructure(program, e->type);
                if ((from && from->c_enum) || (to && to->c_enum)) {
                    s.fail(
                        "E0605",
                        "'as' does not convert a c enum; use " +
                            std::string(to && to->c_enum ? to->name + ".from_raw(v)" : "e.raw()") +
                            " (a closed enum needs a validating match)",
                        e->span);
                }
                const auto* from_backed = BackedEnumeration(program, e->args[0]->type);
                const auto* to_backed = BackedEnumeration(program, e->type);
                if (from_backed || to_backed) {
                    s.fail(
                        "E0605",
                        "'as' does not convert an integer-backed enum; use " +
                            std::string(to_backed ? to_backed->name + ".from_raw(v)" : "e.raw()"),
                        e->span);
                }
            }
            if (is_owned_interface_type(e->type) && !e->type.owned_closure()) {
                auto inner = std::move(e->args[0]);
                if (inner->type == e->type) {
                    e = std::move(inner);
                    break;
                }
                if (inner->type.form != Type::Owner) {
                    s.fail("E0102",
                           "converting to '" + display(e->type) +
                               "' requires an owned value ('new ... as " + display(e->type) + "')",
                           e->span);
                }
                owned_interface_coercion(inner, e->type);
                e = std::move(inner);
                break;
            }
            if (e->type.interface_reference() && !e->type.element->fn_interface()) {
                auto inner = std::move(e->args[0]);
                coerce(inner, e->type);
                e = std::move(inner);
                break;
            }
            if (e->type.simd() || e->args[0]->type.simd()) {
                // H7.3 (spec SIMD rule 4): `v as Simd<U, N>` converts lane by lane with the
                // scalar `as` rules (checked per lane); another lane count is no conversion.
                const auto& from = e->args[0]->type;
                if (!e->type.simd() || !from.simd() || from.length != e->type.length) {
                    s.fail("E0102",
                           "'as' converts a Simd only to a Simd of the same lane count; found `" +
                               display_type(from) + "` as `" + display_type(e->type) +
                               "` (memory::bitcast reinterprets bits)",
                           e->span);
                }
                break;
            }
            if (e->type.character()) {
                s.fail("E0102", "'as char' is not a conversion; use char.from_u32(x): char?",
                       e->span);
            }
            if (e->args[0]->type.character() && !e->type.integer()) {
                s.fail("E0102", "a char converts only to integer types with 'as'", e->span);
            }
            if (!e->type.numeric() ||
                !(e->args[0]->type.numeric() || e->args[0]->type.character())) {
                s.fail("E0102", "'as' requires numeric types", e->span);
            }
            if (e->args[0]->constant) {
                auto value = *e->args[0]->constant;
                if (e->type.floating()) {
                    // D51: an integer that rounds to +-inf as f32 (|v| >= 2^128 - 2^103, only
                    // u128 reaches it) is out of range, as f64 -> f32 overflow is.
                    if (e->type.name == "f32" &&
                        (value >= f32_overflow_integer() || value <= -f32_overflow_integer())) {
                        s.fail("E0501", "constant integer-to-float cast is out of range", e->span);
                    }
                    e->floating_constant = integer_to_floating(value, e->type);
                    if (e->type.half() && std::isinf(*e->floating_constant)) {
                        s.fail("E0501", "constant integer-to-float cast is out of range", e->span);
                    }
                } else {
                    if (value < minimum(e->type) || value > maximum(e->type)) {
                        s.fail("E0501", "constant checked cast is out of range", e->span);
                    }
                    e->constant = value;
                }
            } else if (e->args[0]->floating_constant) {
                double value = *e->args[0]->floating_constant;
                if (e->type.integer()) {
                    if (!floating_in_integer_range(value, e->type)) {
                        s.fail("E0501",
                               "constant float-to-integer cast is non-finite or out of range",
                               e->span);
                    }
                    e->constant = static_cast<Wide>(value);
                } else {
                    const auto half = half_max(e->type);
                    if ((e->type.name == "f32" || half) && std::isfinite(value) &&
                        std::abs(value) >
                            half.value_or(static_cast<double>(std::numeric_limits<float>::max()))) {
                        s.fail("E0501", "constant floating cast is out of range", e->span);
                    }
                    e->floating_constant = round_floating(value, e->type);
                }
            }
            break;
        }
        case Expr::Unary: {
            if (e->text != "!" && operator_call(e, expected)) {
                break; // R4c c7: ops::Neg / ops::BitNot on a user type
            }
            Type target =
                e->text == "!" ? Type{"bool"}
                : expected && expected->numeric()
                    ? *expected
                    : hint(e->args[0]).value_or(Type{IsFloatingLiteral(e->args[0]) ? "f64" : "i32"});
            if (e->text == "-" && e->args[0]->kind == Expr::Integer &&
                e->args[0]->literal == Expr::Literal::Number && target.integer()) {
                e->type = target;
                e->constant = integer(*e->args[0], target, true);
                e->args[0]->type = std::move(target);
                break;
            }
            expression(e->args[0], target);
            e->type = e->args[0]->type;
            if (e->type.simd()) {
                // H7.3 (spec SIMD rule 3): lane-wise `-` (checked on integer lanes), `-%` and
                // `~` (integer lanes).
                const Type& lane = *e->type.element;
                if (e->text == "!" || ((e->text == "~" || e->text == "-%") && !lane.integer())) {
                    s.fail("E0102",
                           "operator '" + e->text + "' does not apply to `" +
                               display_type(e->type) + "` lanes",
                           e->span);
                }
                break;
            }
            if (e->text == "!" && e->type.name != "bool") {
                s.fail("E0102", "logical negation requires bool", e->span);
            }
            if (e->text != "!" && e->text != "-%" && !e->type.numeric()) {
                s.fail("E0102", "numeric unary operator requires a number", e->span);
            }
            if (e->text == "~" && !e->type.integer()) {
                s.fail("E0102", "bitwise complement requires an integer", e->span);
            }
            if (e->text == "-%" && !e->type.integer()) {
                s.fail("E0102", "wrapping operator requires integers", e->span);
            }
            if (e->args[0]->floating_constant) {
                e->floating_constant = e->text == "-" ? -*e->args[0]->floating_constant
                                                      : *e->args[0]->floating_constant;
            }
            if (e->args[0]->constant) {
                Wide v = *e->args[0]->constant;
                if (e->text == "-" || e->text == "-%") {
                    v = fold(e->text, 0, v, e->type, e->span);
                } else if (e->text == "!") {
                    v = !v;
                } else if (e->text == "~") {
                    v = e->type.signed_int() ? ~v : (~v) & maximum(e->type);
                }
                e->constant = v;
            }
            break;
        }
        case Expr::Binary: {
            const auto& op = e->text;
            if (op == "+" &&
                (e->interpolation || text_operand(*e->args[0]) || text_operand(*e->args[1]))) {
                concatenate_text(e);
                break;
            }
            if (op == "??") {
                bool fallback_checked = false;
                if (e->args[0]->kind == Expr::Null) {
                    auto payload = expected;
                    if (!payload) {
                        expression(e->args[1]);
                        fallback_checked = true;
                        payload = e->args[1]->type;
                    }
                    if (payload->name == "void") {
                        s.fail("E0102", "null-default requires a payload value", e->span);
                    }
                    expression(e->args[0], Type::compose(Type::Optional, *payload));
                } else {
                    expression(e->args[0]);
                }
                if (e->args[0]->type.form != Type::Optional) {
                    s.fail("E0102", "null-default left operand must be optional", e->args[0]->span);
                }
                e->type = *e->args[0]->type.element;
                if (!fallback_checked) {
                    expression(e->args[1], e->type);
                }
                break;
            }
            if ((op == "==" || op == "!=") &&
                (e->args[0]->kind == Expr::Null || e->args[1]->kind == Expr::Null)) {
                size_t value_index = e->args[0]->kind == Expr::Null ? 1 : 0;
                expression(e->args[value_index]);
                if (e->args[value_index]->type.form != Type::Optional) {
                    s.fail("E0102", "null comparison requires an optional value", e->span);
                }
                auto value = std::move(e->args[value_index]);
                invalidate_hint(e->args[0].get());
                invalidate_hint(e->args[1].get());
                e->args.clear();
                e->args.push_back(std::move(value));
                e->kind = Expr::OptionalTest;
                e->type = Type{"bool"};
                break;
            }
            if (operator_call(e, expected)) {
                break; // R4c c7: a std::ops method call on a user type
            }
            bool logical = op == "&&" || op == "||";
            bool compare =
                op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
            bool shift = op == "<<" || op == ">>";
            auto a = hint(e->args[0]), b = hint(e->args[1]);
            {
                // fix-distinct-eq nit: look through references like operator_call (`&D == &D`).
                auto pointee = a ? a : b;
                while (pointee && pointee->reference()) {
                    pointee = *pointee->element;
                }
                if (const auto* d = DistinctStructure(program, pointee.value_or(Type{}))) {
                    distinct_compare(e, *d, *pointee);
                    break;
                }
                if (compare && (op == "==" || op == "!=")) {
                    if (const auto* backed =
                            BackedEnumeration(program, pointee.value_or(Type{}))) {
                        backed_enum_compare(e, *backed, *pointee);
                        break;
                    }
                }
            }
            if (!compare && !logical && ((a && a->pointer()) || (b && b->pointer()))) {
                pointer_operator(e->span);
            }
            Type fallback{IsFloatingLiteral(e->args[0]) || IsFloatingLiteral(e->args[1]) ? "f64"
                                                                                       : "i32"};
            // c7 slice 5 (D738): an operand with no hint (a generic call `sum(f, f)`, result
            // `T.Output`) beside an untyped number literal is checked first and types the
            // literal (`sum(f, f) != 4.0` with f: f32 compares f32), instead of the f64 / i32
            // literal fallback.
            std::array<bool, 2> checked{};
            if (!logical && !a && !b && !(!compare && expected && expected->numeric())) {
                const auto number = [&](const E& x) {
                    return IsFloatingLiteral(x) ||
                           (x->kind == Expr::Integer && x->literal == Expr::Literal::Number);
                };
                const bool first = number(e->args[0]), second = number(e->args[1]);
                // `1 + 2 == 3.0` and `id(2) == 2.0` have no hint only because their literals
                // default later; a pre-check would default them to i32 before the float literal
                // is seen (checkable_first).
                if (first != second && checkable_first(e->args[first ? 1 : 0])) {
                    const size_t other = first ? 1 : 0;
                    expression(e->args[other]);
                    checked[other] = true;
                    if (e->args[other]->type.numeric()) {
                        (other == 0 ? a : b) = e->args[other]->type;
                    }
                }
            }
            Type target = logical ? Type{"bool"}
                          : (!compare && expected && expected->numeric())
                              ? *expected
                              : a.value_or(b.value_or(fallback));
            if (!logical && !shift && a && b && a->integer() && b->integer() &&
                (a->signed_int() == b->signed_int() || widens(*a, *b)) &&
                b->bits() > target.bits()) {
                target = *b;
            }
            if (!logical && !(a && a->simd()) && b && b->simd()) {
                target = *b; // `s * v`: the Simd operand sets the type
            }
            // H7.7f (D909 overruled): beside a Simd operand, the other operand is a Simd of
            // the same type or a scalar of its lane type, so an untyped literal takes the lane
            // type (`v * 2.0` on f32x4 = f32 2.0; a shift count too).
            const auto operand_target = [&](const std::optional<Type>& h) -> std::optional<Type> {
                if (target.simd() && !(h && h->simd())) {
                    if (h && !logical && !compare && !(*h == *target.element)) {
                        // Exactly the lane type: no implicit widening of the scalar either.
                        s.fail("E0102",
                               "operator '" + op + "' broadcasts a scalar of the lane type `" +
                                   display_type(*target.element) +
                                   "` only (no implicit conversion); found `" + display_type(*h) +
                                   "`",
                               e->span);
                    }
                    return *target.element;
                }
                return shift ? std::optional<Type>{} : std::optional<Type>{target};
            };
            if (!checked[0]) {
                // A shifted Simd keeps the Simd target (operand_target gives a shift operand
                // none); a shifted scalar still gets the lane type, so simd_binary names it.
                const bool shifted_simd = shift && a && a->simd();
                expression(e->args[0], target.simd() && !shifted_simd
                                           ? operand_target(a)
                                           : std::optional<Type>{target});
            }
            if (!checked[1]) {
                expression(e->args[1], operand_target(b));
            }
            if (e->args[0]->type.pointer() || e->args[1]->type.pointer()) {
                // Pointer compare = address compare (icmp on ptr, unsigned order;
                // history.md#raw-memory Provenance lowering). Both sides were checked against one
                // pointer type.
                if (!compare) {
                    pointer_operator(e->span);
                }
                e->type = Type{"bool"};
                break;
            }
            if (e->args[0]->type.simd() || e->args[1]->type.simd()) {
                simd_binary(e, logical, compare, shift);
                break;
            }
            // `("a" + "b") + ("c" + "d")`: an operand only shows it is text once checked (a
            // parenthesised `+` chain folds to one literal), so the D601 fold runs here too.
            if (op == "+" && (e->args[0]->type.string_view() || e->args[1]->type.string_view())) {
                concatenate_text(e);
                break;
            }
            // A generic call has no hint (`f.get<u64>(&p) != 7`: the result binds only when the
            // call is checked), so the fallback target typed the literal i32 and an optional
            // operand slipped through to lowering (E9000). Same rejection as the hinted path.
            if (!logical && target.numeric() &&
                (e->args[0]->type.form == Type::Optional ||
                 e->args[1]->type.form == Type::Optional)) {
                s.fail("E0102", "operator requires numeric operands", e->span);
            }
            if (shift && !e->args[1]->type.integer()) {
                s.fail("E0102", "shift count must be an integer", e->args[1]->span);
            }
            if (logical && target.name != "bool") {
                s.fail("E0102", "logical operators require bool", e->span);
            }
            const bool wrapping = op == "+%" || op == "-%" || op == "*%";
            // One E0102 per operator: a wrapping operator on a non-integer reports only the
            // wrapping message, not the generic numeric / integers ones as well.
            if (target.character() && !logical) {
                if (!compare) {
                    s.fail("E0102", "char has no arithmetic; convert with 'as u32'", e->span);
                }
            } else if (wrapping && !target.integer()) {
                s.fail("E0102", "wrapping operator requires integers", e->span);
            } else if (!logical &&
                       !(compare && (op == "==" || op == "!=") && target.name == "bool") &&
                       !target.numeric()) {
                s.fail("E0102", "operator requires numeric operands", e->span);
            } else if (target.floating() && !compare && op != "+" && op != "-" && op != "*" &&
                       op != "/") {
                s.fail("E0102", "operator requires integers", e->span);
            }
            e->type = logical || compare ? Type{"bool"} : target;
            if (e->args[0]->constant && e->args[1]->constant) {
                // A char compare folds as its u32 scalars.
                e->constant = fold(op, *e->args[0]->constant, *e->args[1]->constant,
                                   target.character() ? Type{"u32"} : target, e->span);
            }
            if (e->args[0]->floating_constant && e->args[1]->floating_constant) {
                double left = *e->args[0]->floating_constant,
                       right = *e->args[1]->floating_constant;
                if (compare) {
                    if (op == "==") {
                        e->constant = left == right;
                    } else if (op == "!=") {
                        e->constant = left != right;
                    } else if (op == "<") {
                        e->constant = left < right;
                    } else if (op == "<=") {
                        e->constant = left <= right;
                    } else if (op == ">") {
                        e->constant = left > right;
                    } else {
                        e->constant = left >= right;
                    }
                } else {
                    double value = op == "+"   ? left + right
                                   : op == "-" ? left - right
                                   : op == "*" ? left * right
                                               : left / right;
                    e->floating_constant = round_floating(value, target);
                }
            }
            break;
        }
        }
        if (e->type.form == Type::Array && e->type.length == Type::unsized && !unsized_allowed) {
            s.fail("E0102", "a slice's elements cannot be used as one value; index or borrow it",
                   e->span);
        }
        if (expected) {
            allow_index_widening = index_widening;
            coerce(e, *expected);
            allow_index_widening = false;
        }
    }
    // R6a.4e (D850): the statement `[try] io::println($"..");` (any `@runtime::print` fn;
    // `discard`, `return` and a statement `match` scrutinee) becomes `{ var $printN =
    // $print_homeU.Printer.to(kind); [try] $printN.try_write($".."); }`: a hidden handler local
    // (the callee module's `fmt::Handler` type, SA.6 slice 2) takes the text through the handler
    // protocol (stack buffer, no heap). `$print_homeU` is a hidden alias of the callee's module,
    // so a bare `import std::io::println;` works too.
    size_t print_handlers = 0;
    // SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
    // `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
    static std::optional<uint64_t> print_stream(const Module& home, const std::string& leaf) {
        const auto* entry = annotations::Find("runtime", "print");
        for (const auto& f : home.functions) {
            if (f.name != leaf) {
                continue;
            }
            for (const auto& a : f.annotations) {
                if (a.space != "runtime" || a.name != "print" || !a.text || !entry) {
                    continue;
                }
                const auto at = std::ranges::find(entry->choices, std::string_view(*a.text));
                if (at != entry->choices.end()) {
                    return static_cast<uint64_t>(at - entry->choices.begin());
                }
            }
        }
        return std::nullopt;
    }
    // SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
    // name), empty when there is none or more than one.
    std::string print_handler_type(const Module& home) const {
        const auto* marker = handler_marker();
        std::string found;
        size_t count = 0;
        const auto prefix = home.name + '.';
        for (const auto& [interface, key] : program.conformances) {
            if (interface != marker || !key.starts_with(prefix) ||
                key.find('.', prefix.size()) != std::string::npos) {
                continue;
            }
            found = key.substr(prefix.size());
            ++count;
        }
        return count == 1 ? found : std::string{};
    }
    bool print_statement(Stmt& st) {
        if ((st.kind != Stmt::Expression && st.kind != Stmt::Discard && st.kind != Stmt::Return &&
             st.kind != Stmt::Match) ||
            !st.expr) {
            return false;
        }
        E* slot = &st.expr;
        if (st.kind == Stmt::Match) {
            if (st.expr->kind != Expr::Match || st.expr->args.empty()) {
                return false;
            }
            slot = &st.expr->args[0];
        }
        if ((*slot)->kind == Expr::Try && (*slot)->args.size() == 1) {
            slot = &(*slot)->args[0];
        }
        Expr& call = **slot;
        if (call.kind != Expr::Call || call.args.size() != 1 || !text_operand(*call.args[0]) ||
            scopes.HasLocalRoot(call.text)) {
            return false;
        }
        // SA.6 slice 2 (D-C295): the callee declares the rewrite: `@runtime::print("kind")` on a
        // shipped-std fn; its module's `fmt::Handler` type is the hidden local.
        const auto member = FindModuleMember(program, unit, call.text);
        if (!member) {
            return false;
        }
        const auto stream = print_stream(*member->first, member->second);
        const auto handler = stream ? print_handler_type(*member->first) : std::string{};
        if (handler.empty()) {
            return false;
        }
        std::string home;
        for (size_t i = 0; i < program.units.size(); ++i) {
            if (&program.units[i]->module == member->first && program.units[i]->shipped_std) {
                home = "$print_home" + std::to_string(i);
                if (!unit.imports.contains(home)) {
                    if (active_body_ctx && active_body_ctx->speculative) {
                        DeferNonInstanceTask();
                    }
                    unit.imports.try_emplace(home, i);
                }
            }
        }
        if (home.empty()) {
            return false;
        }
        const auto kind = *stream;
        const Span span = call.span;
        const auto name = "$print" + std::to_string(print_handlers++);
        auto init = make_expr();
        init->kind = Expr::Call;
        init->text = home + '.' + handler + ".to";
        init->module_segments = 1;
        init->span = span;
        init->args.push_back(handler_number(kind, span));
        auto binding = make_stmt();
        binding->kind = Stmt::Binding;
        binding->span = span;
        binding->name = name;
        binding->mutable_binding = true;
        binding->expr = std::move(init);
        auto write = make_expr();
        write->kind = Expr::Call;
        write->text = name + ".try_write";
        write->span = span;
        write->args.push_back(std::move(call.args[0]));
        *slot = std::move(write);
        Stmt block;
        block.kind = Stmt::Block;
        block.span = st.span;
        block.statements.push_back(std::move(binding));
        const bool is_inferred_return = inferred_return.site == &st;
        block.statements.push_back(make_stmt(std::move(st)));
        if (is_inferred_return) {
            inferred_return.site = block.statements.back().get();
        }
        st = std::move(block);
        return true;
    }
    // L1 slice 2: whether a struct type (an instance answers by its template) declares method
    // `name`, without the lookup's diagnostics.
    bool has_method(Type type, const std::string& name) {
        while (type.reference() || type.form == Type::Owner) {
            type = *type.element;
        }
        auto structure = program.structures->find(type.name);
        if (structure == program.structures->end()) {
            return false;
        }
        const auto* named =
            structure->second->instance_of ? structure->second->instance_of : structure->second;
        const auto qualified = named->name + '.' + name;
        for (const auto& target : program.units) {
            if (target->module.name != structure->second->module_name) {
                continue;
            }
            for (const auto& f : target->module.functions) {
                if (f.name == qualified) {
                    return true;
                }
            }
        }
        const auto* methods = structure->second->interface_methods.get();
        return methods && methods->contains(name);
    }
    E method_call(E receiver, const std::string& method, Span span) const {
        auto call = make_expr();
        call->span = span;
        if (receiver->kind == Expr::Name) {
            call->kind = Expr::Call;
            call->text = receiver->text + "." + method;
        } else {
            call->kind = Expr::MethodCall;
            call->text = method;
            call->args.push_back(std::move(receiver));
        }
        return call;
    }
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
    void range_value_form(Stmt& st, size_t at, bool inclusive, bool borrowed) {
        auto& view = *st.statements[at];
        const Span head = view.span;
        const std::string counter = view.name;
        const auto range_field = [&](const char* name, Span span) {
            auto base = make_expr();
            base->kind = Expr::Name;
            base->text = counter;
            base->span = span;
            auto member = make_expr();
            member->kind = Expr::Member;
            member->text = name;
            member->span = span;
            member->args.push_back(std::move(base));
            return member;
        };
        view.mutable_binding = true;
        view.expr = std::move(view.expr->args[0]->args[0]);
        // `for (i in &r)` / a `&Range<T>` value: the counter is a copy of the range itself, so
        // `start` steps in the copy, never through the reference (E0104 otherwise).
        if (view.expr->kind == Expr::Borrow && view.expr->text == "&") {
            view.expr = std::move(view.expr->args[0]);
        } else if (borrowed) {
            auto dereference = make_expr();
            dereference->kind = Expr::Dereference;
            dereference->span = view.expr->span;
            dereference->args.push_back(std::move(view.expr));
            view.expr = std::move(dereference);
        }
        const std::string index_name = st.statements[at + 1]->name;
        if (!st.for_enumerate) {
            st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
        auto& loop = *st.statements.back();
        auto compare = make_expr();
        compare->kind = Expr::Binary;
        compare->text = inclusive ? "<=" : "<";
        compare->span = head;
        compare->args.push_back(range_field("start", head));
        compare->args.push_back(range_field("end", head));
        loop.condition = std::move(compare);
        loop.increment->place = range_field("start", head);
        auto& element = *loop.body->statements[0];
        if (st.for_enumerate) {
            auto idx = make_expr();
            idx->kind = Expr::Name;
            idx->text = index_name;
            idx->span = element.span;
            auto pair = make_expr();
            pair->kind = Expr::Initializer;
            pair->text = "$tuple";
            pair->span = element.span;
            pair->field_names = {"0", "1"};
            pair->args.push_back(std::move(idx));
            pair->args.push_back(range_field("start", element.span));
            element.expr = std::move(pair);
            auto bump = make_stmt();
            bump->kind = Stmt::Assign;
            bump->op = "+=";
            bump->span = head;
            bump->place = make_expr();
            bump->place->kind = Expr::Name;
            bump->place->text = index_name;
            bump->place->span = head;
            bump->expr = make_expr();
            bump->expr->kind = Expr::Integer;
            bump->expr->text = "1";
            bump->expr->span = head;
            loop.body->statements.insert(loop.body->statements.begin() + 1, std::move(bump));
        } else {
            element.expr = range_field("start", element.span);
        }
        if (inclusive) {
            // HX1.4 (L627, L1636): a RangeInclusive value ending at the type max stops there.
            auto flag = InclusiveRangeStep(
                loop, [&](Span span) { return range_field("start", span); },
                [&](Span span) { return range_field("end", span); }, counter + "$g", head);
            st.statements.insert(st.statements.end() - 1, std::move(flag));
        }
    }
    static void promote_loop_element_borrow_mut(Stmt& st) {
        if (st.statements.empty() || !st.statements.back() || !st.statements.back()->body) {
            return;
        }
        auto& loop_body = *st.statements.back()->body;
        if (!loop_body.statements.empty() && loop_body.statements[0] &&
            loop_body.statements[0]->expr) {
            Expr* elem = loop_body.statements[0]->expr.get();
            if (st.for_enumerate && elem->kind == Expr::Initializer && elem->args.size() == 2) {
                elem = elem->args[1].get();
            }
            if (elem && elem->kind == Expr::Borrow && elem->text == "&") {
                elem->text = "&mut";
            }
        }
    }
    void for_in_form(Stmt& st, size_t at, const std::optional<Type>& told) {
        st.for_in = false;
        if (!told) {
            return;
        }
        const bool told_mut = told->form == Type::MutableReference;
        Type base = *told;
        while (base.reference() || base.form == Type::Owner) {
            base = *base.element;
        }
        if (base.form == Type::Array) {
            if (!st.for_exclusive && told_mut && st.statements[at] && st.statements[at]->expr &&
                st.statements[at]->expr->kind == Expr::Borrow &&
                st.statements[at]->expr->text == "&") {
                st.for_exclusive = true;
                st.statements[at]->expr->text = "&mut";
                promote_loop_element_borrow_mut(st);
            }
            return;
        }
        if (base.form == Type::Parameter || !program.structures->contains(base.name)) {
            return; // views, arrays and anything else keep the index form (its errors)
        }
        const auto* range_type = program.structures->at(base.name);
        const bool inclusive = program.is_lang_item(LangItem::RangeInclusive, range_type);
        if (inclusive || program.is_lang_item(LangItem::Range, range_type)) {
            if (range_type->instance_args.size() != 1 || !range_type->instance_args[0].integer()) {
                s.fail("E0102",
                       "a `for` over a range needs integer bounds, found " + display_type(*told),
                       st.statements[at]->span);
            }
            range_value_form(st, at, inclusive, told->reference());
            return;
        }
        auto& view = *st.statements[at];
        auto& receiver = view.expr->args[0]->args[0];
        const Span head = view.span;
        const bool exclusive = st.for_exclusive || told_mut;
        if (exclusive && !st.for_exclusive) {
            st.for_exclusive = true;
            promote_loop_element_borrow_mut(st);
        }
        E iterator;
        E place; // `&mut w` over a ref-struct iterator: `w.next()` runs on the place itself
        if (has_method(base, "next")) {
            if (exclusive && base.ref_struct()) {
                // A reference to a ref struct cannot be bound (E0902), so no `$sN = &mut w`;
                // each step borrows `w` for its `next()` call only.
                place = std::move(receiver);
            } else {
                iterator = std::move(receiver);
                if (!exclusive && iterator->kind == Expr::Name &&
                    iterator->text.starts_with("$a")) {
                    // `for (v in make())`: the call result lives in the hidden `$aN`; the loop's
                    // iterator takes it over (a noncopyable iterator would otherwise be E0205).
                    auto moved = make_expr();
                    moved->kind = Expr::Move;
                    moved->text = "move";
                    moved->span = iterator->span;
                    moved->args.push_back(std::move(iterator));
                    iterator = std::move(moved);
                }
                if (exclusive && !told_mut) {
                    auto borrow = make_expr();
                    borrow->kind = Expr::Borrow;
                    borrow->text = "&mut";
                    borrow->span = head;
                    borrow->args.push_back(std::move(iterator));
                    iterator = std::move(borrow);
                }
            }
        } else if (const char* slice = exclusive ? "as_mut_slice" : "as_slice";
                   has_method(base, slice)) {
            view.expr = method_call(std::move(receiver), slice, head);
            return;
        } else if (const char* iter = exclusive ? "iter_mut" : "iter"; has_method(base, iter)) {
            iterator = method_call(std::move(receiver), iter, head);
        } else {
            s.fail("E0102",
                   "cannot iterate over " + display_type(*told) +
                       ": a `for` takes a range, an array, a view, a container with `" +
                       (exclusive ? "as_mut_slice" : "as_slice") +
                       "()` or a std::iter::Iterator (`next(self: &mut Self): Self.Item?`)",
                   head);
        }
        const std::string view_name = view.name;
        const std::string index_name = st.statements[at + 1]->name;
        const bool enumerating = st.for_enumerate;
        if (place) {
            // Drop the view (and index unless enumerating); the loop statement slides into `at`.
            const auto first = st.statements.begin() + static_cast<std::ptrdiff_t>(at);
            st.statements.erase(first, first + (enumerating ? 1 : 2));
        } else {
            view.mutable_binding = true;
            view.expr = std::move(iterator);
            if (!enumerating) {
                st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
            }
        }
        auto& loop = *st.statements.back();
        auto truth = make_expr();
        truth->kind = Expr::Boolean;
        truth->text = "true";
        truth->span = head;
        loop.condition = std::move(truth);
        loop.increment = nullptr;
        auto& body = *loop.body;
        auto element = std::move(body.statements[0]);
        std::vector<S> tail_parts;
        for (size_t k = 1; k + 1 < body.statements.size(); ++k) {
            tail_parts.push_back(std::move(body.statements[k]));
        }
        auto user = std::move(body.statements.back());
        auto step = make_stmt();
        step->kind = Stmt::IfLet;
        const bool wrap_body = enumerating || element->destructure || !tail_parts.empty();
        const std::string iter_item = wrap_body ? (view_name + "$it") : element->name.str();
        step->name = iter_item;
        step->span = {element->span.start, user->span.end};
        auto name = make_expr();
        name->kind = Expr::Name;
        name->text = view_name;
        name->span = element->span;
        step->condition =
            method_call(place ? std::move(place) : std::move(name), "next", element->span);
        if (wrap_body) {
            auto wrapped = make_stmt();
            wrapped->kind = Stmt::Block;
            wrapped->span = user->span;
            auto item_name = make_expr();
            item_name->kind = Expr::Name;
            item_name->text = iter_item;
            item_name->span = element->span;
            auto moved_item = make_expr();
            moved_item->kind = Expr::Move;
            moved_item->text = "move";
            moved_item->span = element->span;
            moved_item->args.push_back(std::move(item_name));
            if (enumerating) {
                auto idx = make_expr();
                idx->kind = Expr::Name;
                idx->text = index_name;
                idx->span = element->span;
                auto pair = make_expr();
                pair->kind = Expr::Initializer;
                pair->text = "$tuple";
                pair->span = element->span;
                pair->field_names = {"0", "1"};
                pair->args.push_back(std::move(idx));
                pair->args.push_back(std::move(moved_item));
                element->expr = std::move(pair);
            } else {
                element->expr = std::move(moved_item);
            }
            wrapped->statements.push_back(std::move(element));
            for (auto& part : tail_parts) {
                wrapped->statements.push_back(std::move(part));
            }
            if (enumerating) {
                auto bump = make_stmt();
                bump->kind = Stmt::Assign;
                bump->op = "+=";
                bump->span = head;
                bump->place = make_expr();
                bump->place->kind = Expr::Name;
                bump->place->text = index_name;
                bump->place->span = head;
                bump->expr = make_expr();
                bump->expr->kind = Expr::Integer;
                bump->expr->text = "1";
                bump->expr->span = head;
                wrapped->statements.push_back(std::move(bump));
            }
            wrapped->statements.push_back(std::move(user));
            step->body = std::move(wrapped);
        } else {
            step->body = std::move(user);
        }
        auto brk = make_stmt();
        brk->kind = Stmt::Break;
        brk->span = head;
        auto stop = make_stmt();
        stop->kind = Stmt::Block;
        stop->span = head;
        stop->statements.push_back(std::move(brk));
        step->otherwise = std::move(stop);
        body.statements.clear();
        body.statements.push_back(std::move(step));
    }
    [[noreturn]] void reject_ignored_result(const Stmt& st,
                                            std::optional<size_t> try_group_end = {}) {
        const bool match = st.kind == Stmt::Match;
        const auto span = st.span;
        auto diagnostic = diagnostic_rules::error(
            s, match ? diagnostic_rules::ignored_match : diagnostic_rules::ignored_result, span,
            match ? "the result of this match must be handled or explicitly discarded"
                  : "a result must be handled, propagated, returned, or explicitly discarded",
            match ? "ignore-match" : "ignore",
            "Handle the failure locally, or review whether it should leave this function or be "
            "ignored.");
        const auto& type = st.expr->type;
        // Only written statements accept prefixes. Do not discard a Linear payload
        // or turn a synthetic match, yield or expression body into a statement.
        if (current_function && !current_function->expression_body && !st.if_let_pattern &&
            span.start < span.end && span.end <= s.text.size() &&
            (match || s.text[span.end - 1] == ';')) {
            const auto hash =
                program.check_index ? program.check_index->EditHash(s) : sha256_hex(s.text);
            const auto offer = [&](std::string title, std::string prefix,
                                   std::optional<size_t> close = {}) {
                if (close) {
                    if (*close <= span.start || *close >= span.end) {
                        return;
                    }
                    prefix += '(';
                }
                auto& fix = diagnostic.facts->reviews.emplace_back(std::move(title), s.path, hash);
                fix.edits.push_back({{span.start, span.start}, prefix});
                if (close) {
                    fix.edits.push_back({{*close, *close}, ")"});
                } else if (match && s.text[span.end - 1] != ';') {
                    fix.edits.push_back({{span.end, span.end}, ";"});
                }
            };
            // Consult the same direct wraps as try, without emitting a second
            // diagnostic for a hypothetical two-step propagation.
            if (result.form == Type::Result && result.error && type.form == Type::Result &&
                type.error && !type.element->contains_result() &&
                !type.element->contains_linear() &&
                (*result.error == *type.error ||
                 direct_wrap(wrapping_enum(*result.error), *type.error) >= 0)) {
                offer("Propagate error with 'try'", "try ", try_group_end);
            }
            if (!type.contains_linear()) {
                offer("Discard the result", "discard ");
            }
        }
        s.fail(std::move(diagnostic));
    }
    bool statement(Stmt& st, bool own_scope = true) {
        if (print_statement(st)) {
            return statement(st, own_scope);
        }
        switch (st.kind) {
        case Stmt::Block: {
            if (own_scope) {
                scopes.Push();
            }
            // Restored on every exit, a failed check (Stop) included (R2.5 debt row).
            const DepthRestore depth(unsafe_depth, unsafe_depth + (st.unsafe_block ? 1 : 0));
            // H7.4 slice 2: an early-exit guard (`if (!arch::has_feature("x")) { return ..; }`)
            // enables x for the rest of this block; dropped at its end, a failed check included.
            struct GuardRestore {
                std::vector<std::vector<std::string>>& guards;
                size_t size;
                ~GuardRestore() {
                    while (guards.size() > size) {
                        guards.pop_back();
                    }
                }
            } guard_restore{feature_guards, feature_guards.size()};
            bool returned = false;
            if (st.range_for && st.statements.size() >= 3 &&
                st.statements[0]->kind == Stmt::Binding &&
                st.statements[1]->kind == Stmt::Binding && !st.statements[0]->annotation &&
                !st.statements[1]->annotation && st.statements.back()->kind == Stmt::For &&
                st.statements.back()->body && st.statements.back()->body->statements.size() >= 2 &&
                st.statements.back()->body->statements[0]->kind == Stmt::Binding) {
                auto is_nonneg_untyped_lit = [](const Expr* ex) {
                    return ex && ex->kind == Expr::Integer &&
                           ex->literal == Expr::Literal::Number && !ex->constant;
                };
                if (is_nonneg_untyped_lit(st.statements[0]->expr.get()) &&
                    is_nonneg_untyped_lit(st.statements[1]->expr.get())) {
                    const std::string& loop_var = st.statements.back()->body->statements[0]->name;
                    const auto expr_has_var = [&](auto& self, const Expr* ex) -> bool {
                        if (!ex || ex->kind == Expr::Cast) {
                            return false;
                        }
                        if (ex->kind == Expr::Name && ex->text == loop_var) {
                            return true;
                        }
                        if (ex->kind == Expr::Unary &&
                            (ex->text == "-" || ex->text == "+" || ex->text == "~")) {
                            return !ex->args.empty() && self(self, ex->args[0].get());
                        }
                        if (ex->kind == Expr::Binary &&
                            (ex->text == "+" || ex->text == "-" || ex->text == "*" ||
                             ex->text == "/" || ex->text == "%" || ex->text == "&" ||
                             ex->text == "|" || ex->text == "^" || ex->text == "<<" ||
                             ex->text == ">>")) {
                            return ex->args.size() >= 2 &&
                                   (self(self, ex->args[0].get()) || self(self, ex->args[1].get()));
                        }
                        return false;
                    };
                    // This scan precedes checking the body. A receiver that depends on a
                    // body binding cannot be resolved or cached in the enclosing scope.
                    std::vector<std::string_view> locals;
                    const auto uses_local = [&](auto& self, const Expr* e) -> bool {
                        if (!e) {
                            return false;
                        }
                        if (e->kind == Expr::Name || e->kind == Expr::Call) {
                            const auto root =
                                std::string_view(e->text).substr(0, e->text.find('.'));
                            if (root == loop_var ||
                                std::ranges::find(locals, root) != locals.end()) {
                                return true;
                            }
                        }
                        return std::ranges::any_of(
                            e->args, [&](const auto& arg) { return self(self, arg.get()); });
                    };
                    std::function<bool(const Expr*)> expr_uses_idx;
                    std::function<bool(const Stmt*)> stmt_uses_idx;
                    expr_uses_idx = [&](const Expr* ex) -> bool {
                        if (!ex) {
                            return false;
                        }
                        if (ex->kind == Expr::Index && ex->args.size() >= 2 &&
                            std::any_of(ex->args.begin() + 1, ex->args.end(), [&](const auto& arg) {
                                return expr_has_var(expr_has_var, arg.get());
                            })) {
                            if (uses_local(uses_local, ex->args[0].get())) {
                                return true;
                            }
                            bool idx_type_usize = true;
                            if (const auto base_hint = hint(ex->args[0])) {
                                Type base = *base_hint;
                                while (base.reference() || base.form == Type::Owner) {
                                    base = *base.element;
                                }
                                if (user_operand(base) && !DistinctStructure(program, base)) {
                                    idx_type_usize = false;
                                    if (const Interface* iface =
                                            program.lang_interface(LangItem::Index)) {
                                        const auto key = ConformanceKey(program, base);
                                        for (auto it = program.conformance_methods.lower_bound(
                                                 {iface, key, "", ""});
                                             it != program.conformance_methods.end() &&
                                             std::get<0>(it->first) == iface &&
                                             std::get<1>(it->first) == key;
                                             ++it) {
                                            if (std::get<3>(it->first) == "index" &&
                                                it->second.first &&
                                                it->second.first->parameters.size() >= 2 &&
                                                it->second.first->parameters[1].type ==
                                                    Type{"usize"}) {
                                                idx_type_usize = true;
                                                break;
                                            }
                                        }
                                    }
                                }
                            }
                            if (idx_type_usize) {
                                return true;
                            }
                        }
                        for (const auto& a : ex->args) {
                            if (expr_uses_idx(a.get())) {
                                return true;
                            }
                        }
                        for (const auto& arm : ex->arms) {
                            if (!arm) {
                                continue;
                            }
                            if (std::ranges::find(arm->bindings, loop_var) != arm->bindings.end()) {
                                continue;
                            }
                            const auto mark = locals.size();
                            locals.insert(locals.end(), arm->bindings.begin(), arm->bindings.end());
                            if (expr_uses_idx(arm->guard.get()) || expr_uses_idx(arm->expr.get()) ||
                                stmt_uses_idx(arm->body.get())) {
                                return true;
                            }
                            locals.resize(mark);
                        }
                        return false;
                    };
                    stmt_uses_idx = [&](const Stmt* snode) -> bool {
                        if (!snode) {
                            return false;
                        }
                        if (snode->kind == Stmt::Block) {
                            const auto mark = locals.size();
                            for (const auto& sub : snode->statements) {
                                if (!sub) {
                                    continue;
                                }
                                if (sub->kind == Stmt::Binding) {
                                    if (expr_uses_idx(sub->expr.get())) {
                                        return true;
                                    }
                                    if (sub->name == loop_var) {
                                        break;
                                    }
                                    locals.push_back(sub->name);
                                    continue;
                                }
                                if (stmt_uses_idx(sub.get())) {
                                    return true;
                                }
                            }
                            locals.resize(mark);
                            return false;
                        }
                        if (expr_uses_idx(snode->expr.get()) ||
                            expr_uses_idx(snode->condition.get()) ||
                            expr_uses_idx(snode->place.get())) {
                            return true;
                        }
                        if (snode->kind == Stmt::IfLet) {
                            if (snode->name != loop_var) {
                                locals.push_back(snode->name);
                                if (stmt_uses_idx(snode->body.get())) {
                                    return true;
                                }
                                locals.pop_back();
                            }
                            return stmt_uses_idx(snode->otherwise.get());
                        }
                        return stmt_uses_idx(snode->init.get()) ||
                               stmt_uses_idx(snode->body.get()) ||
                               stmt_uses_idx(snode->otherwise.get()) ||
                               stmt_uses_idx(snode->increment.get());
                    };
                    if (stmt_uses_idx(st.statements.back()->body->statements[1].get())) {
                        st.statements[0]->annotation = Type{"usize"};
                        st.statements[1]->annotation = Type{"usize"};
                    }
                }
            }
            for (size_t i = 0; i < st.statements.size(); ++i) {
                if (st.for_in && i == 0 && !st.statements[0]->name.starts_with("$a")) {
                    for_in_form(st, 0, hint(st.statements[0]->expr->args[0]->args[0]));
                } else if (st.for_in && i == 1) {
                    for_in_form(st, 1, st.statements[0]->type);
                }
                auto& child = st.statements[i];
                exit_guard.clear();
                const size_t form_mark = statement_forms.size();
                bool r = statement(*child);
                returned = returned || r;
                if (child->destructure && child->destructure->allow_ref &&
                    child->type.reference()) {
                    const std::string ref_op =
                        child->type.form == Type::MutableReference ? "&mut" : "&";
                    int nest_depth = 1;
                    for (size_t j = i + 1; j < st.statements.size() && nest_depth > 0; ++j) {
                        auto& part = *st.statements[j];
                        if (part.destructure) {
                            ++nest_depth;
                        }
                        if (part.destructure_end) {
                            --nest_depth;
                            continue;
                        }
                        if (part.kind == Stmt::Binding && part.expr &&
                            part.expr->kind == Expr::Move && !part.expr->args.empty() &&
                            part.expr->args[0]->kind == Expr::Member &&
                            part.expr->args[0]->args[0]->kind == Expr::Name &&
                            part.expr->args[0]->args[0]->text == child->name) {
                            auto borrow = make_expr();
                            borrow->kind = Expr::Borrow;
                            borrow->text = ref_op;
                            borrow->span = part.expr->span;
                            borrow->args.push_back(std::move(part.expr->args[0]));
                            part.expr = std::move(borrow);
                        }
                    }
                }
                if (child->kind == Stmt::If && !exit_guard.empty()) {
                    feature_guards.push_back(std::move(exit_guard));
                    exit_guard.clear();
                }
                if (st.range_for && i == 0 && st.statements[1]->kind == Stmt::Binding) {
                    // L1 (D-C264): a range `for` counts in one integer type; the second bound
                    // takes the first one's (the parser puts a literal bound second).
                    if (!child->type.integer()) {
                        s.fail("E0102",
                               "a range `for` needs integer bounds, found " +
                                   display_type(child->type),
                               child->span);
                    }
                    if (!st.statements[1]->annotation) {
                        st.statements[1]->annotation = child->type;
                    }
                }
                if (statement_forms.size() > form_mark) {
                    i = if_statement_form(st, i, form_mark);
                }
            }
            if (own_scope) {
                scopes.Pop();
            }
            return returned;
        }
        case Stmt::Binding:
            if (st.async_let) {
                if (!current_function || !current_function->async_function) {
                    s.fail("E0920", "`async let` is allowed only in an `async fn`", st.span);
                }
                if (defer_depth > 0) {
                    s.fail("E0901", "`async let` is not allowed inside `defer`", st.span);
                }
            }
            if (st.annotation) {
                st.annotation = ResolveLocalType(program, unit, scopes, *st.annotation, st.span);
            }
            if (!st.expr) {
                // D1121: a `let` set by the statement form of its `if` initializer (an
                // instance recheck sees it again).
                st.type = *st.annotation;
                st.symbol = symbols_.Bind(st.name, st.type, true, st.span);
                break;
            }
            expression(st.expr, st.async_let ? std::nullopt : st.annotation);
            st.type = st.expr->type;
            if (st.destructure) {
                CheckDestructure(program, unit, s, scopes, st);
            }
            // DF.3b slice 7 (D769): a local may hold a reference to a borrow-carrying value
            // (`let rr = &r`); each use of rr reads r's loans (borrow_cfg referents). Nested
            // forms (`(&R)?`, `&R[2]`, `& &R`) stay E0902 (D745: two-level loans at the top).
            if (ReferencesBorrowing(st.type) && !(st.type.reference() && st.type.element &&
                                                   !ReferencesBorrowing(*st.type.element))) {
                diagnostic_rules::fail(
                    s, diagnostic_rules::nested_binding, st.span,
                    "a reference to a ref struct can only be held at the top level", "bind",
                    "The checker cannot track the inner loans of a nested reference. Keep "
                    "the reference in a top-level local (for example, `let r = &v;`) and "
                    "use that binding directly.",
                    st.name,
                    {{"expression", st.expr->span,
                      "this initializer nests a reference to a value carrying borrows"}});
            }
            if (st.async_let) {
                Type out_type;
                InternedString out_link;
                std::shared_ptr<const InstanceCall> out_call;
                resolve_operation(st.type, st.span, st.expr->span, "async let", out_type, out_link,
                                  out_call);
                if (out_type.contains_linear() || HoldsLinearParameter(program, out_type)) {
                    FailUnconsumed(program, s,
                        out_type,
                        "`async let` cannot bind an operation whose output is linear; `await` it "
                        "directly",
                        st.expr->span, st.expr.get(), "async let");
                }
                if (st.annotation && out_type != *st.annotation) {
                    s.fail("E0102",
                           "expected " + display_type(*st.annotation) + ", found " +
                               display_type(out_type),
                           st.expr->span);
                }
                st.symbol = symbols_.Bind(st.name, st.type, st.mutable_binding, st.span);
                async_let_polls[st.symbol] = out_link;
                st.condition = make_async_let_condition(std::move(out_type), out_link,
                                                        std::move(out_call), st.span);
                break;
            }
            st.symbol = symbols_.Bind(st.name, st.type, st.mutable_binding, st.span);
            break;
        case Stmt::Expression: {
            // A prefix binds more tightly than a binary operator or cast. Save
            // the written operand limit before checking can lower an operator
            // to a call. The closing parenthesis precedes trailing comments.
            std::optional<size_t> try_group_end;
            if (!st.expr->parenthesized &&
                (st.expr->kind == Expr::Binary || st.expr->kind == Expr::Cast)) {
                try_group_end = st.expr->span.end;
            }
            assert_statement = st.expr.get();
            expression(st.expr);
            assert_statement = nullptr;
            if (inferred_return.site == &st && st.expr->type.name != "void") {
                if (inferred_return.void_return) {
                    s.fail("E0102", "return requires a " + display_type(st.expr->type) + " value",
                           *inferred_return.void_return);
                }
                if (st.expr->type.contains_borrow()) {
                    diagnostic_rules::fail(
                        s, diagnostic_rules::borrow_closure_result, st.span,
                        "a closure returning a borrow needs an explicit result type "
                        "and a source for the returned borrow",
                        "return",
                        "Declare a borrowed result type and its input source, or return an owned "
                        "value.",
                        {},
                        {{"loan", st.expr->span, "this expression produces the borrowed result"}});
                }
                current_function->result = st.expr->type;
                move_return_value(st.expr);
                st.kind = Stmt::Return;
                return true;
            }
            if (st.expr->type.contains_result()) {
                reject_ignored_result(st, try_group_end);
            } else if (st.expr->type.contains_linear()) {
                FailUnconsumed(program, s, st.expr->type, "a linear value is never consumed", st.span,
                                st.expr.get(), "ignore");
            }
            // H2.1d: a statement call to a `never` fn ends the path, like `while (true)`.
            return st.expr->kind == Expr::Call && st.expr->terminates;
        }
        case Stmt::Discard:
            expression(st.expr);
            if (st.consume_self) {
                if (current_function && current_function->async_function) {
                    s.fail("E0901", "'consume self;' is not supported inside an async function",
                           st.span);
                }
                if (!current_function || !current_function->receiver ||
                    st.expr->kind != Expr::Name || st.expr->text != "self") {
                    s.fail("E0102", "'consume self;' requires a by-value 'self' receiver", st.span);
                }
                const Type& self_type = st.expr->type;
                if (self_type.reference() || self_type.form != Type::Named ||
                    self_type.form == Type::Owner) {
                    s.fail("E0102", "'consume self;' requires an owned by-value 'self' receiver",
                           st.span);
                }
                const auto found = program.structures->find(self_type.name.str());
                if (found == program.structures->end() || found->second->tuple) {
                    s.fail("E0102", "'consume self;' requires a struct receiver", st.span);
                }
                const Structure& structure = *found->second;
                if (structure.module_name != module.name) {
                    if (structure.linear || (self_type.traits && self_type.traits->linear_root)) {
                        FailForeignDestructure(program, s,
                            self_type,
                            "'consume self;' is only allowed in the type's defining module",
                            st.span);
                    }
                    s.fail("E0206",
                           "'consume self;' on '" + structure.name +
                               "' would skip its destructor; only its defining module may",
                           st.span);
                }
                break;
            }
            // R4-4: a destructuring `let` end marker ends its value (fields moved out).
            if (!st.destructure_end && st.expr->type.contains_linear()) {
                // DF.4a (spec 9 Linear): only a move ends a linear value.
                FailUnconsumed(program, s, st.expr->type, "`discard` cannot end a linear value", st.span,
                                st.expr.get(), "discard");
            }
            break;
        case Stmt::Match:
            check_match(*st.expr, {}, true);
            if (st.expr->type.contains_result()) {
                reject_ignored_result(st);
            } else if (st.expr->type.contains_linear()) {
                FailUnconsumed(program, s, st.expr->type, "the linear value of this match is never consumed",
                                st.span, st.expr.get(), "ignore-match");
            }
            return st.expr->terminates;
        case Stmt::Defer: {
            if (!st.body) {
                return false;
            }
            const size_t saved_depth = defer_depth;
            const size_t saved_loop_floor = defer_loop_floor;
            defer_depth = saved_depth + 1;
            defer_loop_floor = loop_breaks.size();
            const size_t form_mark = statement_forms.size();
            statement(*st.body);
            if (statement_forms.size() > form_mark) {
                if (st.body->kind != Stmt::Block) {
                    auto wrapper = make_stmt();
                    wrapper->kind = Stmt::Block;
                    wrapper->span = st.body->span;
                    wrapper->statements.push_back(std::move(st.body));
                    st.body = std::move(wrapper);
                }
                if_statement_form(*st.body, 0, form_mark);
            }
            defer_depth = saved_depth;
            defer_loop_floor = saved_loop_floor;
            break;
        }
        case Stmt::Assign: {
            {
                PlaceMark target{place_operands, st.place.get()};
                expression(st.place);
            }
            if (!st.place->is_place) {
                s.fail("E0106", "assignment requires an addressable place", st.place->span);
            }
            // c7 slice 4: `a[i] = v` / `a[i] op= v` write through `a.index_mut(i)`.
            if (!st.place->mutable_place && !mutable_index(*st.place)) {
                const Expr* root = st.place.get();
                while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                       !root->args[0]->type.reference()) {
                    root = root->args[0].get();
                }
                if (root->kind == Expr::Dereference &&
                    root->args[0]->type.form == Type::ConstPointer) {
                    s.fail("E0104", "cannot write through a `const T*`; use a `T*`",
                           st.place->span);
                }
                if (foreign_root(*st.place) >= 0) {
                    s.fail("E0602",
                           "cannot assign to read-only C storage (`extern C let`); declare it "
                           "`extern C var`",
                           st.place->span);
                }
                if (root->kind == Expr::Name && root->link_name.starts_with("crux_static_")) {
                    // H4.3 (spec 4): no `static mut`; T's own API mutates it.
                    s.fail("E0862",
                           "a static is never assigned; mutate it through its type's API "
                           "(`Atomic`, `Mutex`, ..)",
                           st.place->span);
                }
                s.fail("E0104", "cannot assign through an immutable place", st.place->span);
            }
            st.type = st.place->type;
            // DF.2 (D128): a borrow stored through a reference to a ref struct may carry only
            // the loans the referent already holds there; src/borrow checks it (E0204).
            st.value_first = through_index_mut(st.place.get());
            if (st.op != "=") {
                auto bin = make_expr();
                bin->kind = Expr::Binary;
                bin->text = st.op.substr(0, st.op.size() - 1);
                bin->span = st.span;
                auto name = make_expr();
                name->kind = Expr::PlaceValue;
                name->type = st.type;
                name->span = st.span;
                bin->args.push_back(std::move(name));
                bin->args.push_back(std::move(st.expr));
                st.expr = std::move(bin);
            }
            expression(st.expr, st.type);
            // `f |= x` on a c enum: distinct_compare wrapped the Binary back into the enum type
            // (checked above). The compound statement (borrowing, lowering) reads args[1] of a
            // Binary and the old value from the place, so it keeps the repr-typed Binary: the
            // same IR integer as the enum.
            if (st.op != "=" && st.expr->kind == Expr::PointerMethod &&
                st.expr->text == "distinct_repr" && st.expr->args[0]->kind == Expr::Binary) {
                st.expr = std::move(st.expr->args[0]);
            }
            if (st.value_first && st.op != "=" && st.expr->kind == Expr::Call) {
                st.expr->operands_first = true; // `a[i] op= v` on a user type: v before the place
            }
            bit_constant(st.place->bit_width, st.type, *st.expr);
            break;
        }
        case Stmt::Return:
            if (defer_depth > 0) {
                s.fail("E0106", "`return` cannot leave a `defer`", st.span);
            }
            if (current_function && current_function->never_result) {
                s.fail("E0815", "a `never` function cannot return", st.span);
            }
            if (inferred_return.site && !inferred_return.void_return) {
                inferred_return.void_return = st.span;
            }
            if (wrap_return(st)) {
                return statement(st);
            }
            if (st.expr) {
                site_expression(st.expr, result);
                move_return_value(st.expr);
            } else if (result.name != "void") {
                s.fail("E0102", "return requires a " + result.name + " value", st.span);
            }
            return true;
        case Stmt::If: {
            expression(st.condition, Type{"bool"});
            // H7.4: `if (arch::has_feature("x") && ..)` enables x in its then-block only.
            std::vector<std::string> guard;
            feature_guard_names(*st.condition, guard);
            const bool guarded = !guard.empty();
            if (guarded) {
                feature_guards.push_back(std::move(guard));
            }
            bool a = false;
            try {
                a = statement(*st.body);
            } catch (...) {
                if (guarded) {
                    feature_guards.pop_back();
                }
                throw;
            }
            if (guarded) {
                feature_guards.pop_back();
            }
            bool b = st.otherwise ? statement(*st.otherwise) : false;
            // H7.4 slice 2: the then-block never falls through, so the rest of the enclosing
            // block runs only with the condition false (read by Stmt::Block).
            exit_guard.clear();
            if (a && !st.otherwise) {
                feature_exit_names(*st.condition, exit_guard);
            }
            return a && b;
        }
        case Stmt::IfLet: {
            expression(st.condition);
            const auto& scrutinee = st.condition->type;
            // Spec l.263: a borrowed scrutinee (`&opt`, `&mut opt`, or any `&T?` / `&mut T?`
            // value) binds the payload as `&T` / `&mut T`; a value scrutinee binds it by value.
            const bool borrowed =
                scrutinee.reference() && scrutinee.element->form == Type::Optional;
            if (scrutinee.form != Type::Optional && !borrowed) {
                s.fail("E0102", "if let requires an optional scrutinee", st.condition->span);
            }
            scopes.Push();
            st.type = borrowed ? Type::compose(scrutinee.form, *scrutinee.element->element)
                               : *scrutinee.element;
            ChargeValueResults(program, s, st.type, st.span);
            st.symbol = symbols_.Bind(st.name, st.type, false, st.span);
            bool a = statement(*st.body, false);
            scopes.Pop();
            bool b = st.otherwise ? statement(*st.otherwise) : false;
            return a && b;
        }
        case Stmt::While:
        case Stmt::For: {
            scopes.Push();
            if (st.init) {
                statement(*st.init);
            }
            if (st.condition) {
                expression(st.condition, Type{"bool"});
            }
            if (!st.label.empty()) {
                for (const auto& frame : loop_breaks) {
                    if (frame.label == st.label) {
                        s.fail("E0911",
                               "label '" + st.label + "' shadows the label of an enclosing loop",
                               st.span);
                    }
                }
            }
            loop_breaks.push_back({false, false, st.label});
            statement(*st.body);
            if (st.increment) {
                statement(*st.increment);
            }
            const bool broke = loop_breaks.back().broke;
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            if (!st.label.empty() && !used) {
                s.fail("E0912",
                       "label '" + st.label +
                           "' is never used; remove it or name it in a 'break' / 'continue'",
                       st.span);
            }
            scopes.Pop();
            // Only a literal `while (true)` (parentheses allowed) without a break targeting it
            // never completes normally; other constant conditions are not inferred.
            return st.kind == Stmt::While && st.condition && st.condition->kind == Expr::Boolean &&
                   st.condition->text == "true" && !broke;
        }
        case Stmt::ConstFor: {
            if (auto* ctx = active_body_ctx) {
                ctx->has_const_for = true;
            } else {
                program.has_const_for = true;
            }
            if (!st.const_for) {
                return false;
            }
            if (active_body_ctx && active_body_ctx->speculative) {
                st.const_for = std::make_shared<Stmt::ConstForInfo>(*st.const_for);
            }
            std::optional<Binding> found_var;
            bool is_variant_fields = false;
            int match_fn_arity = -1;
            if (st.expr) {
                std::string recv_name;
                Span recv_span = st.expr->span;
                std::string mname;
                if (st.expr->kind == Expr::MethodCall && st.expr->args.size() == 1 &&
                    st.expr->args[0]->kind == Expr::Name) {
                    recv_name = st.expr->args[0]->text;
                    recv_span = st.expr->args[0]->span;
                    mname = st.expr->text;
                } else if (st.expr->kind == Expr::Call && st.expr->args.empty()) {
                    const auto dot = st.expr->text.rfind('.');
                    if (dot != std::string::npos && scopes.HasLocalRoot(st.expr->text)) {
                        recv_name = st.expr->text.substr(0, dot);
                        mname = st.expr->text.substr(dot + 1);
                    }
                }
                if (!mname.empty() && mname == "fields" && !st.expr->type_args) {
                    is_variant_fields = true;
                } else if (!mname.empty() &&
                           (mname == "match_fn0" || mname == "match_fn1" || mname == "match_fn2")) {
                    match_fn_arity = mname == "match_fn0" ? 0 : (mname == "match_fn1" ? 1 : 2);
                }
                if (is_variant_fields || match_fn_arity >= 0) {
                    for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
                        if (const auto it = i->find(recv_name); it != i->end()) {
                            found_var = it->second;
                            break;
                        }
                    }
                    const ConstForHandle want_handle =
                        is_variant_fields ? ConstForHandle::Variant : ConstForHandle::Method;
                    if (!found_var || !const_for_symbols.contains(found_var->id) ||
                        const_for_symbols.at(found_var->id) != want_handle) {
                        s.fail("E0805",
                               "`const for` iterable must be `meta::fields<T>()`, "
                               "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                               "`m.match_fn*()`",
                               st.expr->span);
                    }
                    if (st.expr->kind == Expr::Call) {
                        auto obj = make_expr();
                        obj->kind = Expr::Name;
                        obj->text = recv_name;
                        obj->span = recv_span;
                        st.expr->text = mname;
                        st.expr->kind = Expr::MethodCall;
                        st.expr->args.push_back(std::move(obj));
                    }
                    st.expr->args[0]->symbol = found_var->id;
                    st.expr->args[0]->type = found_var->type;
                }
            }
            if (match_fn_arity >= 0) {
                if (const auto* code =
                        BuiltinArgumentError(*st.expr, static_cast<size_t>(match_fn_arity))) {
                    s.fail(code,
                           "meta::Method.match_fn" + std::to_string(match_fn_arity) + " takes " +
                               std::to_string(match_fn_arity) + " type argument" +
                               (match_fn_arity == 1 ? "" : "s"),
                           st.expr->span);
                }
                if (st.const_for->bounds.empty()) {
                    s.fail("E0805",
                           "`const for` over `m.match_fn*()` requires at least a return type "
                           "parameter `<R>`",
                           st.span);
                }
                std::vector<Type> resolved_prefixes;
                resolved_prefixes.reserve(static_cast<size_t>(match_fn_arity));
                if (st.expr->type_args) {
                    for (const auto& ta : *st.expr->type_args) {
                        resolved_prefixes.push_back(ResolveLocalType(program, unit, scopes, ta.type, ta.span));
                    }
                }
                for (auto& p : st.const_for->bounds) {
                    p.type = ScopedParameter(unit, st.span, p.name);
                }
                ResolveBounds(program, unit, st.const_for->bounds, BoundSite::kLocal);
                std::vector<GenericParam> loop_params;
                if (const auto* active_params = ActiveTypeParameters(program)) {
                    loop_params = *active_params;
                }
                for (const auto& p : st.const_for->bounds) {
                    loop_params.push_back(p);
                }
                struct ParamScope {
                    Program& program;
                    const std::vector<GenericParam>* prev;
                    ~ParamScope() {
                        SetActiveTypeParameters(program, prev);
                    }
                } param_scope{program, ActiveTypeParameters(program)};
                SetActiveTypeParameters(program, &loop_params);
                std::vector<Type> fn_params = resolved_prefixes;
                for (size_t i = 0; i + 1 < st.const_for->bounds.size(); ++i) {
                    fn_params.push_back(st.const_for->bounds[i].type);
                }
                const Type fn_ret = st.const_for->bounds.back().type;
                const Type fn_type = Type::function_pointer(std::move(fn_params), fn_ret);
                st.const_for->kind = Stmt::ConstForInfo::Kind::MethodSig;
                st.const_for->parent_variant_symbol = found_var->id;
                st.const_for->target_type = const_for_method_targets.at(found_var->id);
                st.const_for->prefix_types = std::move(resolved_prefixes);
                st.const_for->field_type = fn_type;
                st.expr->type = Type{"void"};
                if (!st.label.empty()) {
                    for (const auto& frame : loop_breaks) {
                        if (frame.label == st.label) {
                            s.fail("E0911",
                                   "label '" + st.label +
                                       "' shadows the label of an enclosing loop",
                                   st.span);
                        }
                    }
                }
                scopes.Push();
                st.name = st.const_for->var_name;
                st.type = fn_type;
                st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
                struct MultiParamCleanup {
                    std::vector<const GenericParam*>& cf_params;
                    size_t count = 0;
                    ~MultiParamCleanup() {
                        while (count-- > 0) {
                            cf_params.pop_back();
                        }
                    }
                } mp_cleanup{const_for_params, st.const_for->bounds.size()};
                for (const auto& bp : st.const_for->bounds) {
                    const_for_params.push_back(&bp);
                }
                loop_breaks.push_back({false, false, st.label});
                try {
                    statement(*st.body);
                } catch (...) {
                    loop_breaks.pop_back();
                    scopes.Pop();
                    throw;
                }
                const bool used = loop_breaks.back().label_used;
                loop_breaks.pop_back();
                if (!st.label.empty() && !used) {
                    s.fail("E0912",
                           "label '" + st.label +
                               "' is never used; remove it or name it in a 'break' / 'continue'",
                           st.span);
                }
                scopes.Pop();
                return false;
            }
            bool is_variants = false;
            bool is_methods = false;
            int parent_variant_symbol = -1;
            Type target;
            if (is_variant_fields) {
                if (st.const_for->bounds.size() > 1) {
                    s.fail("E0805",
                           "`const for` takes at most one field-type parameter `<F: Bounds>`",
                           st.const_for->bounds[1].span);
                }
                parent_variant_symbol = found_var->id;
                target = const_for_variant_enums.at(parent_variant_symbol);
                st.const_for->kind = Stmt::ConstForInfo::Kind::VariantFields;
                st.const_for->parent_variant_symbol = parent_variant_symbol;
            } else {
                if (!st.expr || st.expr->kind != Expr::Call || !st.expr->args.empty() ||
                    scopes.HasLocalRoot(st.expr->text)) {
                    s.fail("E0805",
                           "`const for` iterable must be `meta::fields<T>()`, "
                           "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                           "`m.match_fn*()`",
                           st.expr ? st.expr->span : st.span);
                }
                const auto selected = FindModuleMember(program, unit, st.expr->text);
                if (!selected ||
                    program.builtin_family(*selected->first, selected->second) !=
                        BuiltinFamily::Meta ||
                    (selected->second != "fields" && selected->second != "variants" &&
                     selected->second != "methods")) {
                    s.fail("E0805",
                           "`const for` iterable must be `meta::fields<T>()`, "
                           "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                           "`m.match_fn*()`",
                           st.expr->span);
                }
                is_variants = selected->second == "variants";
                is_methods = selected->second == "methods";
                if (is_variants) {
                    if (!st.const_for->bounds.empty()) {
                        s.fail("E0805",
                               "`const for` over `meta::variants<E>()` takes no field-type "
                               "parameter",
                               st.const_for->bounds[0].span);
                    }
                    if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                        s.fail(code, "meta::variants<E>() takes one type argument", st.expr->span);
                    }
                    target =
                        ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                    if (!is_meta_enum(program, target) && !is_self_enum_ok(target)) {
                        s.fail("E0102",
                               "type " + display_type(target) +
                                   " does not implement meta::Enum (expected an `enum`)",
                               st.expr->span);
                    }
                    st.const_for->kind = Stmt::ConstForInfo::Kind::Variants;
                } else if (is_methods) {
                    if (!st.const_for->bounds.empty()) {
                        s.fail("E0805",
                               "`const for` over `meta::methods<T>()` takes no type parameter",
                               st.const_for->bounds[0].span);
                    }
                    if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                        s.fail(code, "meta::methods<T>() takes one type argument", st.expr->span);
                    }
                    target =
                        ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                    if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                        s.fail("E0102",
                               "type " + display_type(target) +
                                   " does not implement meta::Record (expected a `struct` or `c "
                                   "struct`)",
                               st.expr->span);
                    }
                    st.const_for->kind = Stmt::ConstForInfo::Kind::Methods;
                } else {
                    if (st.const_for->bounds.size() > 1) {
                        s.fail("E0805",
                               "`const for` takes at most one field-type parameter `<F: Bounds>`",
                               st.const_for->bounds[1].span);
                    }
                    if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                        s.fail(code, "meta::fields<T>() takes one type argument", st.expr->span);
                    }
                    target =
                        ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                    if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                        s.fail("E0102",
                               "type " + display_type(target) +
                                   " does not implement meta::Record (expected a `struct` or `c "
                                   "struct`)",
                               st.expr->span);
                    }
                    st.const_for->kind = Stmt::ConstForInfo::Kind::Fields;
                }
            }
            st.const_for->target_type = target;
            st.expr->type = Type{"void"};
            if (!st.label.empty()) {
                for (const auto& frame : loop_breaks) {
                    if (frame.label == st.label) {
                        s.fail("E0911",
                               "label '" + st.label + "' shadows the label of an enclosing loop",
                               st.span);
                    }
                }
            }
            if (is_methods) {
                const auto* method_template =
                    RequireLangStruct(program, LangItem::Method, s, st.span);
                const Type meth_type =
                    InstantiateType(program, method_template, nullptr, {target}, &unit, st.span);
                st.const_for->field_type = meth_type;
                scopes.Push();
                st.name = st.const_for->var_name;
                st.type = meth_type;
                st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
                const_for_symbols[st.symbol] = ConstForHandle::Method;
                const_for_method_targets[st.symbol] = target;
                struct MethodCleanup {
                    std::unordered_map<int, ConstForHandle>& syms;
                    std::unordered_map<int, Type>& targets;
                    int sym;
                    ~MethodCleanup() {
                        syms.erase(sym);
                        targets.erase(sym);
                    }
                } meth_cleanup{const_for_symbols, const_for_method_targets, st.symbol};
                loop_breaks.push_back({false, false, st.label});
                try {
                    statement(*st.body);
                } catch (...) {
                    loop_breaks.pop_back();
                    scopes.Pop();
                    throw;
                }
                const bool used = loop_breaks.back().label_used;
                loop_breaks.pop_back();
                if (!st.label.empty() && !used) {
                    s.fail("E0912",
                           "label '" + st.label +
                               "' is never used; remove it or name it in a 'break' / 'continue'",
                           st.span);
                }
                scopes.Pop();
                return false;
            }
            if (is_variants) {
                const auto* variant_template =
                    RequireLangStruct(program, LangItem::Variant, s, st.span);
                const Type var_type =
                    InstantiateType(program, variant_template, nullptr, {target}, &unit, st.span);
                st.const_for->field_type = var_type;
                scopes.Push();
                st.name = st.const_for->var_name;
                st.type = var_type;
                st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
                const_for_symbols[st.symbol] = ConstForHandle::Variant;
                const_for_variant_enums[st.symbol] = target;
                struct VariantCleanup {
                    std::unordered_map<int, ConstForHandle>& syms;
                    std::unordered_map<int, Type>& enums;
                    int sym;
                    ~VariantCleanup() {
                        syms.erase(sym);
                        enums.erase(sym);
                    }
                } var_cleanup{const_for_symbols, const_for_variant_enums, st.symbol};
                loop_breaks.push_back({false, false, st.label});
                try {
                    statement(*st.body);
                } catch (...) {
                    loop_breaks.pop_back();
                    scopes.Pop();
                    throw;
                }
                const bool used = loop_breaks.back().label_used;
                loop_breaks.pop_back();
                if (!st.label.empty() && !used) {
                    s.fail("E0912",
                           "label '" + st.label +
                               "' is never used; remove it or name it in a 'break' / 'continue'",
                           st.span);
                }
                scopes.Pop();
                return false;
            }
            if (!st.const_for->bounds.empty()) {
                for (auto& p : st.const_for->bounds) {
                    p.type = ScopedParameter(unit, st.span, p.name);
                }
                ResolveBounds(program, unit, st.const_for->bounds, BoundSite::kLocal);
            }
            GenericParam field_param;
            if (!st.const_for->bounds.empty()) {
                field_param = st.const_for->bounds[0];
            } else {
                field_param.name = "$field$" + std::to_string(symbols_.FreshId(st.span));
                field_param.span = st.span;
                field_param.ref = true;
                field_param.linear = true;
                field_param.linear_bound = true;
                field_param.type = ScopedParameter(unit, st.span, field_param.name);
                auto traits = std::make_shared<TypeTraits>();
                traits->copyable = false;
                traits->borrows = true;
                traits->mutable_borrows = true;
                traits->share = false;
                traits->transfer = false;
                traits->reload_safe = false;
                traits->plain = false;
                traits->zero_valid = false;
                field_param.type.traits = std::move(traits);
            }
            st.const_for->param_name = field_param.name;
            if (!st.const_for->bounds.empty()) {
                if (!TypeMentionsParameter(target)) {
                    if (is_variant_fields) {
                        const auto found = program.enumerations->find(target.name);
                        if (found != program.enumerations->end()) {
                            for (const auto& variant : found->second->variants) {
                                if (variant.inactive) {
                                    continue;
                                }
                                for (const auto& field : variant.fields) {
                                    if (const auto why = const_for_bound_miss(
                                            program, st.const_for->bounds[0], field.type);
                                        !why.empty()) {
                                        s.fail("E0806",
                                               "variant '" + variant.name + "' field '" +
                                                   field.name + "' of " + display_type(target) +
                                                   " does not satisfy `const for` bound '" +
                                                   st.const_for->bounds[0].name + "': " + why,
                                               st.span);
                                    }
                                }
                            }
                        }
                    } else {
                        const auto found = program.structures->find(target.name);
                        if (found != program.structures->end()) {
                            for (const auto& field : found->second->fields) {
                                if (!meta_field_visible(*found->second, field, module.name)) {
                                    continue;
                                }
                                if (const auto why = const_for_bound_miss(
                                        program, st.const_for->bounds[0], field.type);
                                    !why.empty()) {
                                    s.fail("E0806",
                                           "field '" + field.name + "' of " + display_type(target) +
                                               " does not satisfy `const for` bound '" +
                                               st.const_for->bounds[0].name + "': " + why,
                                           st.span);
                                }
                            }
                        }
                    }
                } else if (current_function) {
                    fn_const_for_reqs.push_back({current_function, target, st.const_for->bounds[0],
                                                 st.span, module.name, is_variant_fields});
                }
            }
            const auto* field_template = RequireLangStruct(program, LangItem::Field, s, st.span);
            std::vector<GenericParam> loop_params;
            if (const auto* active_params = ActiveTypeParameters(program)) {
                loop_params = *active_params;
            }
            loop_params.push_back(field_param);
            struct ParamScope {
                Program& program;
                const std::vector<GenericParam>* prev;
                ~ParamScope() {
                    SetActiveTypeParameters(program, prev);
                }
            } param_scope{program, ActiveTypeParameters(program)};
            SetActiveTypeParameters(program, &loop_params);
            const Type field_type = InstantiateType(program, field_template, nullptr,
                                                  {target, field_param.type}, &unit, st.span);
            st.const_for->field_type = field_type;
            scopes.Push();
            st.name = st.const_for->var_name;
            st.type = field_type;
            st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
            const_for_symbols[st.symbol] =
                is_variant_fields ? ConstForHandle::VariantField : ConstForHandle::StructField;
            struct SymCleanup {
                std::unordered_map<int, ConstForHandle>& set;
                int sym;
                std::vector<const GenericParam*>& cf_params;
                bool has_param = false;
                ~SymCleanup() {
                    set.erase(sym);
                    if (has_param) {
                        cf_params.pop_back();
                    }
                }
            } sym_cleanup{const_for_symbols, st.symbol, const_for_params, false};
            if (!st.const_for->bounds.empty()) {
                const_for_params.push_back(&st.const_for->bounds[0]);
                sym_cleanup.has_param = true;
            }
            loop_breaks.push_back({false, false, st.label});
            try {
                statement(*st.body);
            } catch (...) {
                loop_breaks.pop_back();
                scopes.Pop();
                throw;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            if (!st.label.empty() && !used) {
                s.fail("E0912",
                       "label '" + st.label +
                           "' is never used; remove it or name it in a 'break' / 'continue'",
                       st.span);
            }
            scopes.Pop();
            return false;
        }
        case Stmt::Break:
        case Stmt::Continue:
            if (loop_breaks.empty()) {
                s.fail("E0105", "break/continue requires an enclosing loop", st.span);
            }
            if (st.label.empty()) {
                if (defer_depth > 0 && loop_breaks.size() <= defer_loop_floor) {
                    s.fail("E0106", "break/continue cannot leave a `defer`", st.span);
                }
                st.loop_depth = -1;
                if (st.kind == Stmt::Break) {
                    loop_breaks.back().broke = true;
                }
                break;
            }
            {
                size_t target = loop_breaks.size();
                while (target > 0 && loop_breaks[target - 1].label != st.label) {
                    --target;
                }
                if (target == 0) {
                    s.fail("E0910", "no enclosing loop is labeled '" + st.label + "'", st.span);
                }
                if (defer_depth > 0 && target - 1 < defer_loop_floor) {
                    s.fail("E0106", "break/continue cannot leave a `defer`", st.span);
                }
                auto& frame = loop_breaks[target - 1];
                frame.label_used = true;
                if (st.kind == Stmt::Break) {
                    frame.broke = true;
                }
                st.loop_depth = static_cast<int>(target - 1);
            }
            break;
        }
        return false;
    }

    // `base.field` once `base` is checked (the Member case; CI.3 a fn-pointer field callee).
    void member_of_checked_base(E& e) {
        const Field* f = nullptr;
        size_t index = 0;
        for (size_t deref_steps = 0;; ++deref_steps) {
            dereference(e->args[0]);
            std::tie(f, index) = field(e->args[0]->type, e->text, e->span, false);
            if (f) {
                break;
            }
            if (deref_steps >= max_deref_steps) {
                s.fail("E0102",
                       "deref recursion limit (" + std::to_string(max_deref_steps) +
                           ") reached while looking up field '" + e->text + "'",
                       e->span);
            }
            if (!try_deref_step(e->args[0], e->span) &&
                !try_raw_pointer_deref_step(e->args[0], e->span,
                                            "field access '" + e->text + "'")) {
                std::tie(f, index) = field(e->args[0]->type, e->text, e->span, true);
                break;
            }
        }
        // D2.6 (L-OWN.4b): materialize an rvalue base as a statement temporary so field access
        // produces a real subplace (e.g. `mk().s.view()` borrows `mk()` without copying `s` into
        // a second unconsumed temporary).
        if (!e->args[0]->is_place) {
            auto temporary = make_expr();
            temporary->kind = Expr::Temporary;
            temporary->span = e->args[0]->span;
            temporary->type = e->args[0]->type;
            temporary->symbol = symbols_.FreshId(temporary->span);
            temporary->is_place = true;
            temporary->args.push_back(std::move(e->args[0]));
            e->args[0] = std::move(temporary);
        }
        if (!CUnionType(program, e->args[0]->type)) {
            e->bit_width = layout::BitWidth(*f); // H3.3a: a bitfield place
        }
        links_.IndexMember(*e, *f);
        if (auto found = program.structures->find(e->args[0]->type.name);
            found != program.structures->end() && !found->second->tuple) {
            Span at = (!e->args.empty() && e->args[0]->span.end < e->span.end)
                          ? MemberAfter(s.text, e->args[0]->span.end)
                          : Span{};
            if (at.end <= at.start) {
                at = e->span;
            }
            WarnFieldDeprecated(program, unit, s, *found->second, index, at);
        }
        // H3.1b3 (spec section 15 C unions): a member read / write / borrow is unsafe;
        // nothing tracks the active member.
        if (CUnionType(program, e->args[0]->type)) {
            if (unsafe_depth == 0) {
                s.fail("E0612",
                       "c union member '" + e->text +
                           "' access requires an `unsafe { }` block (no active member is "
                           "tracked)",
                       e->span);
            }
            e->union_member = true;
        }
        e->type = f->type;
        // H3.2a: a field of a packed record (or any place inside one) may sit below its
        // natural alignment.
        if (const auto* packed = PackedRecord(program, e->args[0]->type);
            packed || e->args[0]->packed_align != 0) {
            const uint64_t natural = natural_alignment(f->type);
            uint64_t align = natural;
            if (packed) {
                align = layout::FieldAlignment(natural, *packed, *f, *program.target);
            }
            if (e->args[0]->packed_align != 0) {
                align = std::min(align, e->args[0]->packed_align);
            }
            e->packed_align = align < natural ? align : 0;
        }
        e->field_indices.push_back(index);
        e->is_place = e->args[0]->is_place;
        e->mutable_place = e->args[0]->mutable_place;
        raw_value_check(*e);
    }
    // Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
    // calls around it have too few arguments. In a probe analysis the arguments of a call with
    // the wrong argument count are still checked (their errors dropped), so a nested call is
    // indexed before the count error ends the declaration.
    void probe_arguments(E& e, bool instance) {
        const DeprecatedSuppressGuard dep_guard(true);
        if (!program.resolutions || !program.resolutions->probing || program.units.empty() ||
            program.units.front().get() != &unit) {
            return;
        }
        for (size_t i = instance ? 1 : 0; i < e->args.size(); ++i) {
            // A Stop mid-argument (a match arm's scope, a loop, a slice base) must not leak
            // into the next argument.
            const Unwind restore(*this);
            try {
                expression(e->args[i]);
            } catch (const Stop&) { // NOLINT(bugprone-empty-catch): errors dropped on purpose
            }
        }
    }

  public:
    Checker(Program& program, Unit& unit, SemanticOptions options, const PassReport* report)
        : Checker(program, unit, options, *unit.source, nullptr) {
        if (auto* work = report ? report->m_Work.ForUnit(unit.shipped_std) : nullptr) {
            bodies_checked_ = &work->bodies_checked;
        }
    }
    Checker(Program& program, Unit& unit, SemanticOptions options, Source& source_override,
            uint64_t* bodies_checked)
        : options_(options), bodies_checked_(bodies_checked), s(source_override),
          module(unit.module), unit(unit), program(program) {}
    void init_worker_from(Checker& parent) {
        functions = parent.functions;
        scopes.ModuleScope() = parent.scopes.ModuleScope();
        cached_reexport_homes_ = parent.reexport_homes();
        cached_reexport_homes_ready_ = true;
        user_annotations_checked = parent.user_annotations_checked;
        symbols_.InitializeWorkerFrom(parent.symbols_);
    }
    bool focused_cursor() const noexcept {
        auto* index = program.resolutions;
        return index && index->probing && index->probe_focus && !program.units.empty() &&
               &unit == program.units[0].get();
    }
    const Function* canonical_current_fn(const Function* f) const noexcept {
        return (active_body_ctx && active_body_ctx->canonical_fn) ? active_body_ctx->canonical_fn
                                                                  : f;
    }
    // Runs before signatures resolve (units deps first) so array lengths can name constants
    // declared anywhere in a module or in its imports. Forward const-to-const references stay
    // unsupported. Loop 1 (register_functions) runs first, apart, so the types dump can show its
    // diagnostics (P3.4b s8 L4).
    void register_functions() {
        for (auto& f : module.functions) {
            // A parser placeholder (D227) registers poisoned: calls to it abort silently.
            if (!f.destructor_target.empty() || (f.poisoned && !f.placeholder)) {
                continue;
            }
            if (!recover(s, [&] {
                    // A real function takes a placeholder's name over (D227).
                    // IS1 A6: a qualified member keys by name + qualifier.
                    const auto key = f.conformance_qualifier ? qualified_member_name(f) : f.name;
                    if (const auto found = functions.find(key);
                        found != functions.end() && !found->second->placeholder) {
                        s.fail("E0101", "duplicate function '" + key + "'", f.span);
                    }
                    // D670: `static_assert` names the assertion in both forms (spec section 13).
                    if (f.name == "static_assert") {
                        s.fail("E0101", "'static_assert' is reserved for static assertions",
                               f.span);
                    }
                    functions[key] = &f;
                })) {
                f.poisoned = true;
            }
        }
    }
    void constants() {
        // L-7 slice 6: which constants call a const fn or read one that does (`[K.f]`, K a
        // call constant), in any declaration order; they all wait for the body pass.
        for (bool grew = true; grew;) {
            grew = false;
            for (auto& c : module.constants) {
                if (!c.placeholder && !c.poisoned && !call_names.contains(c.name) &&
                    holds_const_call(*c.expr)) {
                    call_names.insert(c.name);
                    grew = true;
                }
            }
        }
        for (auto& c : module.constants) {
            // L-7 slice 3: a call to a `const fn` runs once that fn's body is checked: the
            // constant waits for the body pass (run(), const fns first).
            if (call_names.contains(c.name)) {
                call_constants.push_back(&c);
                continue;
            }
            // D671: a layout query needs struct fields resolved: checked after signatures.
            // PF1.c: a composite literal needs struct fields resolved too, and so does a
            // struct / array constant naming one (`up: Vec3 = UP`, in any order).
            if (!c.placeholder && !c.poisoned &&
                (holds_layout_query(*c.expr) || composite_constant(c) ||
                 (c.expr->kind == Expr::Name &&
                  (c.type.form == Type::Array ||
                   (c.type.form == Type::Named && c.type.bits() == 0))))) {
                late_constants.push_back(&c);
                late_names.insert(c.name);
                c.late = true;
                continue;
            }
            check_constant(c);
        }
    }
    void check_constant(Constant& c) {
        clear_hint_cache();
        if (!c.placeholder && (c.poisoned || recover(s, [&] { constant(c); }))) {
            clear_hint_cache();
            return;
        }
        clear_hint_cache();
        // Still bound, so uses abort silently instead of reporting an unknown name.
        c.poisoned = true;
        constant_initializer = false;
        if (!scopes.Current().contains(c.name)) {
            scopes.Current()[c.name] = {c.type, -1, false, {}, {}, c.link_name, true};
        }
    }
    // L-7 slice 3: const items calling a `const fn` (or naming such an item), checked in the
    // body pass after this unit's const fn bodies.
    std::vector<Constant*> call_constants;
    std::unordered_set<std::string> call_names;
    bool holds_const_call(const Expr& e) {
        if (e.kind == Expr::MethodCall && e.text == "raw") {
            return true;
        }
        if (e.kind == Expr::Call && !scopes.HasLocalRoot(e.text)) {
            if (e.text.ends_with(".raw") || e.text.ends_with(".from_raw")) {
                return true;
            }
            if (const auto m = memory_intrinsic_name(e.text); m && *m == "type_id") {
                return true;
            }
            if (const auto mb = meta_builtin_name(e.text);
                mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
                return true;
            }
            if (const auto found = functions.find(e.text);
                found != functions.end() && found->second->const_fn) {
                return true;
            }
            if (const auto selected = FindModuleMember(program, unit, e.text);
                selected && selected->first != &module) {
                for (const auto& f : selected->first->functions) {
                    if (f.name == selected->second && f.const_fn) {
                        return true;
                    }
                }
            }
        }
        // A dotted name reads a member of its first segment (`K.attrs[0]`).
        if (e.kind == Expr::Name && call_names.contains(e.text.substr(0, e.text.find('.')))) {
            return true;
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [&](const E& arg) { return arg && holds_const_call(*arg); });
    }
    const Function* const_callee(const Expr& call, bool any) const {
        return const_callee_of(program, call, any);
    }
    // Runs a checked constant expression that did not fold through `const fn` calls; an
    // evaluation failure is E0835 naming `what` (the constant context).
    // `always`: a call constant reading another one's parts (`K.f + 1`) runs with no call.
    void run_const_calls(E& e, const std::string& what, bool always = false) {
        if (e->constant || e->floating_constant || (!always && !calls_const_fn(*e))) {
            return;
        }
        const auto hooks = const_generics();
        const auto outcome = const_eval::expression(
            *e, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
        if (!outcome.error.empty()) {
            s.fail("E0835", what + ": " + outcome.error,
                   outcome.at.end > outcome.at.start ? outcome.at : e->span);
        }
        if (outcome.value && e->type.form == Type::Named &&
            (e->type.integer() || e->type.name == "bool")) {
            e->constant = *outcome.value;
        } else if (outcome.value && e->type.form == Type::Named && e->type.floating()) {
            e->floating_constant = const_eval::float_value(*outcome.value); // L-7 slice 4
        }
    }
    const_eval::Generics const_generics() {
        return ConstGenericsOf(program, layout_types, module.name);
    }
    bool calls_const_fn(const Expr& e) const {
        return const_callee(e, true) ||
               std::any_of(e.args.begin(), e.args.end(),
                           [&](const E& arg) { return arg && calls_const_fn(*arg); });
    }
    // L-7 slice 3: a const fn's checked body within the v1 subset may run at compile time
    // (const_ready); anything else is E0901 naming the construct.
    void const_fn_subset(Function& f) {
        // L-7 slice 6: a generic const fn runs per call with its type arguments; values of a
        // type parameter are not runnable (the Subset refuses them), layout queries are.
        if (const auto refused = const_eval::refused_construct(
                f, [&](const Expr& call) { return const_callee(call, true); }, &program)) {
            s.fail("E0901",
                   "const fn '" + f.name + "' uses " + refused->second +
                       ", which cannot run at compile time",
                   refused->first);
        }
        f.const_ready = true;
    }
    // Source names a tree calls / reads (unchecked: by spelling, shadowing over-approximates).
    static void spelled(const Expr& e, std::vector<std::string>& calls,
                        std::vector<std::string>& names) {
        // A dotted name (`K.f`) depends on its first segment.
        (e.kind == Expr::Call ? calls : names)
            .push_back(e.kind == Expr::Call ? e.text : e.text.substr(0, e.text.find('.')));
        for (const auto& arg : e.args) {
            if (arg) {
                spelled(*arg, calls, names);
            }
        }
    }
    static void spelled(const Stmt& st, std::vector<std::string>& calls,
                        std::vector<std::string>& names) {
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                spelled(**e, calls, names);
            }
        }
        for (const auto& child : st.statements) {
            spelled(*child, calls, names);
        }
        for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
            if (*child) {
                spelled(**child, calls, names);
            }
        }
    }
    // L-7 slice 3 review: a const fn body may read a const item that itself calls a const fn
    // (`const S = sq(3); const fn g(x) { return x + S; }`), so bodies and call constants go in
    // dependency order: a body after the call constants it names, a constant after every
    // const fn its calls reach. What a cycle leaves keeps the old order (fns, then items).
    std::vector<std::pair<Function*, Constant*>> const_order(const std::vector<Function*>& fns) {
        struct Uses {
            std::vector<std::string> calls, names;
        };
        std::unordered_map<std::string, Function*> by_name;
        std::unordered_map<const Function*, Uses> fn_uses;
        for (Function* f : fns) {
            by_name[f->name] = f;
            if (f->body) {
                spelled(*f->body, fn_uses[f].calls, fn_uses[f].names);
            }
        }
        std::vector<Constant*> constants = std::exchange(call_constants, {});
        std::unordered_map<const Constant*, Uses> constant_uses;
        for (Constant* c : constants) {
            spelled(*c->expr, constant_uses[c].calls, constant_uses[c].names);
        }
        std::unordered_set<std::string> waiting(call_names.begin(), call_names.end());
        std::unordered_set<const Function*> placed_fns;
        std::unordered_set<const Constant*> placed_constants;
        const auto names_ready = [&](const Uses& uses) {
            return std::none_of(uses.names.begin(), uses.names.end(),
                                [&](const std::string& n) { return waiting.contains(n); });
        };
        const auto calls_ready = [&](const Uses& uses) {
            std::vector<std::string> stack = uses.calls;
            std::unordered_set<const Function*> seen;
            while (!stack.empty()) {
                const auto found = by_name.find(stack.back());
                stack.pop_back();
                if (found == by_name.end() || !seen.insert(found->second).second) {
                    continue;
                }
                if (!placed_fns.contains(found->second)) {
                    return false;
                }
                const Uses& inner = fn_uses[found->second];
                stack.insert(stack.end(), inner.calls.begin(), inner.calls.end());
            }
            return true;
        };
        std::vector<std::pair<Function*, Constant*>> out;
        for (bool progress = true; progress;) {
            progress = false;
            for (Function* f : fns) {
                if (!placed_fns.contains(f) && names_ready(fn_uses[f])) {
                    out.emplace_back(f, nullptr);
                    placed_fns.insert(f);
                    progress = true;
                }
            }
            for (Constant* c : constants) {
                const Uses& uses = constant_uses[c];
                if (!placed_constants.contains(c) && names_ready(uses) && calls_ready(uses)) {
                    out.emplace_back(nullptr, c);
                    placed_constants.insert(c);
                    waiting.erase(c->name);
                    progress = true;
                }
            }
        }
        for (Function* f : fns) {
            if (!placed_fns.contains(f)) {
                out.emplace_back(f, nullptr);
            }
        }
        for (Constant* c : constants) {
            if (!placed_constants.contains(c)) {
                out.emplace_back(nullptr, c);
            }
        }
        return out;
    }
    // D671: const items whose initializer holds memory::size_of / align_of / offset_of, checked
    // once struct fields and instances resolve (array lengths and signatures cannot name them).
    std::vector<Constant*> late_constants;
    // A const naming a late const is late too, kept in module order (forward const-to-const
    // references stay unsupported), so a chain folds in dependency order.
    std::unordered_set<std::string> late_names;
    // D690: a late const of an imported module (`d::SZ`, an item import) makes this one late
    // too; imports check first (constants() and layout_constants() run deps first).
    bool names_imported_late_constant(const Expr& e) {
        const auto selected = FindModuleMember(program, unit, e.text);
        if (!selected || selected->first == &module || !selected->first->constant_index) {
            return false;
        }
        const Constant* found = FindConstant(*selected->first, selected->second);
        return found && found->late;
    }
    bool holds_layout_query(const Expr& e) {
        if (LayoutQueryName(program, unit, e) || meta_builtin_name(e.text) == "has_hidden" ||
            (e.kind == Expr::Name &&
             (late_names.contains(e.text) || names_imported_late_constant(e)))) {
            return true;
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [&](const E& arg) { return arg && holds_layout_query(*arg); });
    }
    // HX1.5 (L621): every constant fits the representation at the declaration (E0501), used
    // or not (an unused `big = 300` on u8 passed before; uses check the same literal).
    void c_enum_ranges(const Structure& d) {
        for (const auto& member : d.c_enum_members) {
            auto literal = c_enum_literal(member, member.span);
            expression(literal, d.fields[0].type);
        }
    }
    static E clone_parsed_expr(const Expr& src) {
        auto copy = crux::make_expr();
        copy->kind = src.kind;
        copy->span = src.span;
        copy->text = src.text;
        copy->literal = src.literal;
        copy->cast_type = src.cast_type;
        copy->type_args = src.type_args;
        copy->type_args_on_type = src.type_args_on_type;
        copy->module_segments = src.module_segments;
        copy->args.reserve(src.args.size());
        for (const auto& arg : src.args) {
            copy->args.push_back(arg ? clone_parsed_expr(*arg) : nullptr);
        }
        return copy;
    }
    void backed_enum_ranges(Enumeration& en) {
        const Type& repr = *en.repr_type;
        const Wide lo = minimum(repr), hi = maximum(repr);
        Wide next = 0;
        bool overflowed = false;
        std::map<Wide, size_t> seen;
        for (size_t i = 0; i < en.variants.size(); ++i) {
            Variant& variant = en.variants[i];
            Wide val = 0;
            if (variant.discriminant) {
                E disc = clone_parsed_expr(*variant.discriminant);
                {
                    const Unwind restore(*this);
                    constant_initializer = true;
                    expression(disc, repr);
                }
                if (!disc->constant) {
                    s.fail("E0501",
                           "enum discriminant for '" + en.name + "." + variant.name +
                               "' must be a constant integer expression",
                           disc->span);
                }
                val = *disc->constant;
                if (val < lo || val > hi) {
                    s.fail("E0501",
                           "enum discriminant " + WideDecimal(val) + " for '" + en.name + "." +
                               variant.name + "' is outside range of '" + display_type(repr) + "'",
                           disc->span);
                }
            } else {
                if (overflowed) {
                    s.fail("E0501",
                           "enum discriminant for '" + en.name + "." + variant.name +
                               "' overflows backing type '" + display_type(repr) + "'",
                           variant.span);
                }
                val = next;
            }
            const auto [it, inserted] = seen.emplace(val, i);
            if (!inserted) {
                Diagnostic diag{
                    "E0101",
                    "duplicate discriminant value " + WideDecimal(val) + " for variant '" +
                        variant.name + "' in enum '" + en.name + "'",
                    variant.span,
                    s.locate(variant.span),
                };
                diag.related.push_back({s.locate(en.variants[it->second].span),
                                        "variant '" + en.variants[it->second].name +
                                            "' already uses " + WideDecimal(val)});
                s.fail(std::move(diag));
            }
            variant.discriminant_value = val;
            variant.has_discriminant = true;
            if (val == hi) {
                overflowed = true;
            } else {
                next = val + 1;
                overflowed = false;
            }
        }
    }
    void layout_constants() {
        // PF1.c: dependency order, so a late const may name one declared below it (a field
        // default naming a module const); a cycle or an unknown name falls back to module
        // order, which reports it.
        std::unordered_set<std::string> pending_names;
        for (const Constant* c : late_constants) {
            pending_names.insert(c->name);
        }
        std::vector<Constant*> pending = late_constants;
        while (!pending.empty()) {
            std::vector<Constant*> blocked;
            for (Constant* c : pending) {
                if (names_pending(*c->expr, pending_names, c->name)) {
                    blocked.push_back(c);
                    continue;
                }
                check_constant(*c);
                pending_names.erase(c->name);
            }
            if (blocked.size() == pending.size()) {
                for (Constant* c : blocked) {
                    check_constant(*c);
                }
                break;
            }
            pending = std::move(blocked);
        }
        late_constants.clear();
    }
    static bool names_pending(const Expr& e, const std::unordered_set<std::string>& pending,
                              const std::string& self) {
        if (e.kind == Expr::Name && e.text != self && pending.contains(e.text)) {
            return true;
        }
        return std::any_of(e.args.begin(), e.args.end(),
                           [&](const E& arg) { return arg && names_pending(*arg, pending, self); });
    }
    // H4.3 (spec 12 rule 8, history.md#memory-model F): T must be Share and the initializer
    // constant (E0862). Fills what lowering emits: the byte image (empty = all zero: .bss), size,
    // alignment (`@layout::align` raises it) and placement (an InteriorMut inside = writable).
    void static_value(GlobalDeclaration& g) {
        const DeprecatedSuppressGuard dep_guard(FindDeprecation(g.annotations).has_value());
        // R8.5: a `thread_local static` is never shared (each thread has its own copy), but no
        // thread-exit destructor runs, so its type has no cleanup.
        if (g.per_thread && g.type.needs_cleanup()) {
            s.fail("E0862",
                   "thread_local static type '" + display_type(g.type) +
                       "' needs cleanup; no destructor runs at thread exit",
                   g.span);
        }
        if (!g.per_thread && !MarkerType(program, g.type, true)) {
            s.fail("E0862",
                   "static type '" + display_type(g.type) + "' is not Share" +
                       MarkerFailureTail(program, g.type, true) +
                       "; wrap the state in a synchronized type (`Atomic`, `Mutex`)",
                   g.span);
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = CheckedIrShape(types, program, g.type, open);
        if (!laid) {
            s.fail("E0862", "static type '" + display_type(g.type) + "' has no fixed layout",
                   g.span);
        }
        g.size = types.alloc_size(*laid);
        g.align = std::max<uint64_t>(types.alignment(*laid), 1);
        for (const auto& a : g.annotations) {
            if (a.space == "layout" && a.name == "align" && a.number) {
                g.align = std::max<uint64_t>(g.align, *a.number);
            }
        }
        g.writable = g.type.traits && g.type.traits->interior;
        g.image.assign(g.size, '\0');
        static_image(g.initializer, g.type, 0, g);
        if (std::ranges::all_of(g.image, [](char byte) { return byte == 0; })) {
            g.image.clear();
        }
    }
    // Returns the static aggregate form if `init` is an array / literal / optional / enum
    // constructor (every sub-value folded into `g.image` at `offset`), else false.
    bool static_aggregate(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g,
                          bool check_privacy = true) {
        lowering::IrTypes types;
        std::set<std::string> open;
        if ((init->kind == Expr::ArrayLiteral || init->kind == Expr::ArrayRepeat) &&
            type.form == Type::Array && type.element && type.length != Type::unsized) {
            const auto element = CheckedIrShape(types, program, *type.element, open);
            const uint64_t width = element ? types.alloc_size(*element) : 0;
            if (init->kind == Expr::ArrayLiteral) {
                if (init->args.size() != type.length) {
                    s.fail("E0102",
                           "array literal has " + std::to_string(init->args.size()) +
                               " elements; expected " + std::to_string(type.length),
                           init->span);
                }
                for (size_t i = 0; i < init->args.size(); ++i) {
                    static_image(init->args[i], *type.element, offset + i * width, g);
                }
            } else {
                const LocalNames locals = LocalBindingNames(scopes);
                if (FoldLength(program, unit, *init->count, &locals) != type.length) {
                    s.fail("E0102",
                           "repeat literal count must equal the array length " +
                               std::to_string(type.length),
                           init->count->span);
                }
                static_image(init->args[0], *type.element, offset, g);
                for (uint64_t i = 1; i < type.length && width > 0; ++i) {
                    std::memcpy(g.image.data() + offset + i * width, g.image.data() + offset,
                                width);
                }
            }
            return true;
        }
        if (init->kind == Expr::Null && type.form == Type::Optional) {
            return true;
        }
        if (init->kind == Expr::Present && type.form == Type::Optional && type.element &&
            !init->args.empty()) {
            if (type.null_niche()) {
                static_image(init->args[0], *type.element, offset, g);
                return true;
            }
            const auto laid = CheckedIrShape(types, program, type, open);
            if (!laid) {
                return false;
            }
            g.image[offset] = 1;
            static_image(init->args[0], *type.element,
                         offset + lowering::FieldOffset(types, *laid, {1}), g);
            return true;
        }
        if (init->kind == Expr::Variant && type.form == Type::Named && program.enumerations) {
            const auto found = program.enumerations->find(type.name);
            if (found != program.enumerations->end() && init->symbol >= 0 &&
                static_cast<size_t>(init->symbol) < found->second->variants.size()) {
                const auto& en = *found->second;
                const size_t vi = static_cast<size_t>(init->symbol);
                const auto laid = CheckedIrShape(types, program, type, open);
                if (!laid) {
                    return false;
                }
                if (en.repr_type) {
                    const uint64_t width = types.alloc_size(*laid);
                    const Wide val = en.variants[vi].has_discriminant
                                         ? en.variants[vi].discriminant_value
                                         : static_cast<Wide>(vi);
                    for (uint64_t b = 0; b < width && b < 32; ++b) {
                        g.image[offset + b] =
                            static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                    }
                    return true;
                }
                for (uint64_t b = 0; b < 4; ++b) {
                    g.image[offset + b] =
                        static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
                }
                const auto& fields = en.variants[vi].fields;
                for (size_t i = 0; i < init->args.size() && i < fields.size(); ++i) {
                    static_image(init->args[i], fields[i].type,
                                 offset + lowering::FieldOffset(types, *laid, {1 + vi, i}), g);
                }
                return true;
            }
        }
        if (type.form != Type::Named || init->kind != Expr::Initializer) {
            return false;
        }
        const auto found = program.structures->find(type.name);
        if (found == program.structures->end() || found->second->c_union) {
            return false;
        }
        const Structure& record = *found->second;
        const Structure& own = record.instance_of ? *record.instance_of : record;
        const auto cut = init->text.find_last_of(".:");
        const std::string spelled =
            (cut == std::string::npos ? init->text : init->text.substr(cut + 1));
        if (spelled.substr(0, spelled.find('<')) != own.name) {
            return false;
        }
        const auto laid = CheckedIrShape(types, program, type, open);
        const auto field_at = [&](std::string_view name) {
            for (size_t i = 0; i < record.fields.size(); ++i) {
                if (record.fields[i].name == name) {
                    return i;
                }
            }
            return record.fields.size();
        };
        std::vector<bool> given(record.fields.size(), false);
        for (size_t i = 0; i < init->field_names.size(); ++i) {
            const auto& name = init->field_names[i];
            const size_t at = field_at(name);
            if (at == record.fields.size()) {
                s.fail("E0102",
                       "struct '" + own.name + "' has no field '" + name + "' to initialize here",
                       init->args[i]->span);
            }
            if (given[at]) {
                s.fail("E0101", "duplicate field '" + name + "' in '" + own.name + "' initializer",
                       init->args[i]->span);
            }
            if (check_privacy &&
                (!record.fields[at].public_symbol ||
                 PackageHidden(program, unit, record.fields[at], own.module_name)) &&
                own.module_name != unit.module.name) {
                s.fail("E0111", "field '" + name + "' of '" + own.name + "' is private",
                       init->args[i]->span);
            }
            given[at] = true;
            static_image(init->args[i], record.fields[at].type,
                         offset + lowering::FieldOffset(types, *laid, {at}), g);
        }
        for (size_t i = 0; i < given.size(); ++i) {
            if (given[i]) {
                continue;
            }
            if (auto value = field_default(own, i, init->span)) { // RF1.a
                static_image(value, record.fields[i].type,
                             offset + lowering::FieldOffset(types, *laid, {i}), g);
                continue;
            }
            s.fail("E0102", "missing field '" + record.fields[i].name + "' in initializer",
                   init->span);
        }
        return true;
    }
    // RF1.a (spec section 9): field `index` of `structure` has a default -> a Name expression
    // reading its hidden constant (checked in the struct's own module), else nullptr.
    E field_default(const Structure& structure, size_t index, Span span) {
        const Structure& own = structure.instance_of ? *structure.instance_of : structure;
        if (index >= own.fields.size() || !own.fields[index].has_default) {
            return nullptr;
        }
        const auto name = default_constant_name(own.name, own.fields[index].name);
        for (auto& candidate : program.units) {
            if (candidate->module.name != own.module_name) {
                continue;
            }
            const Constant* found = FindConstant(candidate->module, name);
            if (!found) {
                return nullptr;
            }
            if (found->poisoned) {
                throw Poisoned{};
            }
            auto e = make_expr();
            e->kind = Expr::Name;
            e->text = name;
            e->span = span;
            if (static_view_literal(*found)) {
                view_constant_use(*e, *found); // `name: StringView = "x"` in a ref struct
                return e;
            }
            if (composite_constant(*found)) {
                return composite_use(*found->expr, span); // PF1.c: `m: f32[4] = [0.0; 4]`
            }
            e->type = found->type;
            e->symbol = found->symbol;
            e->constant = found->expr->constant;
            e->floating_constant = found->expr->floating_constant;
            e->link_name = found->link_name;
            e->is_place = true;
            return e;
        }
        return nullptr;
    }
    // RF1.c (D1029): a use of a static view constant becomes its literal (a static-text loan in
    // the borrow checker, the shared text global in lowering).
    static void view_constant_use(Expr& e, const Constant& c) {
        const Expr& literal = *c.expr;
        e.kind = Expr::Integer;
        e.literal = literal.literal;
        e.text = literal.text;
        e.args.clear();
        if (literal.literal == Expr::Literal::DirEntries) {
            e.args.reserve(literal.args.size());
            for (const auto& arg : literal.args) {
                e.args.push_back(clone_constant_expr(*arg, e.span));
            }
        }
        e.embed_pending = literal.embed_pending;
        e.type = c.type;
        e.module_segments = 0;
        e.symbol = -1;
        e.link_name.clear();
        e.constant.reset();
        e.floating_constant.reset();
        e.is_place = false;
        e.mutable_place = false;
    }
    // PF1.c (P-007): the first element of a checked composite constant that is not a folded
    // scalar, `none` or a nested array / struct / enum literal of them; nullptr = all constant.
    static const Expr* non_constant_element(const Expr& e) {
        if (e.constant || e.floating_constant || e.kind == Expr::Null ||
            (e.kind == Expr::Integer && e.literal == Expr::Literal::Text && e.type.string_view())) {
            return nullptr;
        }
        switch (e.kind) {
        case Expr::ArrayLiteral:
        case Expr::ArrayRepeat:
        case Expr::Initializer:
        case Expr::Variant:
        case Expr::Present:
            for (const auto& arg : e.args) {
                if (!arg) {
                    return &e;
                }
                if (const Expr* bad = non_constant_element(*arg)) {
                    return bad;
                }
            }
            return nullptr;
        default:
            return &e;
        }
    }
    // PF1.c: a use of a composite constant = a fresh copy of its checked tree at `span`. Scalar
    // leaves become bare folded literals (no symbol, no link name), so the copy refers to
    // nothing of the defining module and reads the same in any function or module.
    E composite_use(const Expr& e, Span span) const {
        return clone_constant(e, span);
    }
    // L-7 slice 4b: a const fn's result value of `type` as a checked composite constant tree
    // (ArrayLiteral / Initializer over folded leaves, the PF1.c form). A part the Machine
    // cannot express (an enum, a missing field) becomes a bare Name non_constant_element names.
    E constant_tree(const const_eval::Value& v, const Type& type, Span span) {
        auto e = make_expr();
        e->span = span;
        e->type = type;
        const auto leaf_bad = [&] {
            e->kind = Expr::Name;
            return std::move(e);
        };
        if (type.form == Type::Named && type.character()) {
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Char;
            e->constant = v.bits;
            e->text = WideDecimal(v.bits);
            return e;
        }
        if (type.form == Type::Named && type.string_view() && v.text) {
            e->kind = Expr::Integer;
            e->literal = Expr::Literal::Text;
            e->text = *v.text;
            return e;
        }
        if (type.form == Type::Named && (type.integer() || type.name == "bool")) {
            e->kind = type.name == "bool" ? Expr::Boolean : Expr::Integer;
            e->literal = Expr::Literal::Number;
            e->constant = v.bits;
            e->text = type.name == "bool" ? (v.bits != 0 ? "true" : "false")
                                          : WideDecimal(v.bits); // u64 / i128 / u128 too
            return e;
        }
        if (type.form == Type::Named && type.floating()) {
            e->kind = Expr::Float;
            e->literal = Expr::Literal::Number;
            e->floating_constant = const_eval::float_value(v.bits);
            e->text = std::to_string(*e->floating_constant);
            return e;
        }
        if (type.form == Type::Optional && type.element) {
            if (v.bits == 0) {
                e->kind = Expr::Null;
                return e;
            }
            if (v.parts.size() != 1) {
                return leaf_bad();
            }
            e->kind = Expr::Present;
            e->args.push_back(constant_tree(v.parts[0], *type.element, span));
            return e;
        }
        if (type.form == Type::Array && type.element) {
            if (v.parts.size() != type.length) {
                return leaf_bad();
            }
            e->kind = Expr::ArrayLiteral;
            for (const auto& part : v.parts) {
                e->args.push_back(constant_tree(part, *type.element, span));
            }
            return e;
        }
        // RF2.d.6 (D1098): an enum value (tag in bits, payload fields in parts) is a Variant.
        if (type.form == Type::Named) {
            if (const auto enumeration = program.enumerations->find(type.name);
                enumeration != program.enumerations->end()) {
                const auto& variants = enumeration->second->variants;
                if (v.bits < 0 || v.bits >= static_cast<Wide>(variants.size())) {
                    return leaf_bad();
                }
                const Variant& variant = variants[static_cast<size_t>(v.bits)];
                if (v.parts.size() != variant.fields.size()) {
                    return leaf_bad();
                }
                e->kind = Expr::Variant;
                e->symbol = static_cast<int>(v.bits);
                e->text = type.name.str() + "." + variant.name;
                for (size_t i = 0; i < v.parts.size(); ++i) {
                    e->field_names.push_back(variant.fields[i].name);
                    e->field_indices.push_back(i);
                    e->args.push_back(constant_tree(v.parts[i], variant.fields[i].type, span));
                }
                return e;
            }
        }
        const auto found = type.form == Type::Named ? program.structures->find(type.name)
                                                    : program.structures->end();
        if (found == program.structures->end() || found->second->c_union ||
            v.parts.size() != found->second->fields.size()) {
            return leaf_bad();
        }
        e->kind = Expr::Initializer;
        e->text = type.name.str();
        for (size_t i = 0; i < v.parts.size(); ++i) {
            const Field& f = found->second->fields[i];
            e->field_names.push_back(f.name);
            e->field_indices.push_back(i);
            e->args.push_back(constant_tree(v.parts[i], f.type, span));
        }
        return e;
    }
    void static_const_value(const const_eval::Value& v, const Type& type, uint64_t offset,
                            GlobalDeclaration& g, Span span) {
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = CheckedIrShape(types, program, type, open);
        if (!laid) {
            s.fail("E0862", "static type '" + display_type(type) + "' has no fixed layout", span);
        }
        const uint64_t width = types.alloc_size(*laid);
        if (offset + width > g.image.size()) {
            s.fail("E0862", "static initializer does not fit its type", span);
        }
        if (type.form == Type::Named &&
            (type.integer() || type.character() || type.name == "bool")) {
            for (uint64_t b = 0; b < width && b < 32; ++b) {
                g.image[offset + b] =
                    static_cast<char>(static_cast<unsigned>(v.bits >> (8 * b)) & 0xFFU);
            }
            return;
        }
        if (type.form == Type::Named && type.floating()) {
            if (width == 4) {
                const auto narrow = static_cast<float>(const_eval::float_value(v.bits));
                std::memcpy(g.image.data() + offset, &narrow, sizeof narrow);
            } else if (width == 8) {
                const double wide = const_eval::float_value(v.bits);
                std::memcpy(g.image.data() + offset, &wide, sizeof wide);
            }
            return;
        }
        if ((type.pointer() || type.fn_pointer()) && v.bits == 0) {
            return;
        }
        if (type.form == Type::Optional && type.element) {
            if (v.bits == 0) {
                return;
            }
            if (v.parts.size() == 1) {
                if (!type.null_niche()) {
                    g.image[offset] = 1;
                }
                const uint64_t payload_off =
                    type.null_niche() ? 0 : lowering::FieldOffset(types, *laid, {1});
                static_const_value(v.parts[0], *type.element, offset + payload_off, g, span);
                return;
            }
        }
        if (type.form == Type::Array && type.element && type.length != Type::unsized) {
            const auto elem = CheckedIrShape(types, program, *type.element, open);
            const uint64_t elem_width = elem ? types.alloc_size(*elem) : 0;
            for (size_t i = 0; i < v.parts.size() && i < type.length; ++i) {
                static_const_value(v.parts[i], *type.element, offset + i * elem_width, g, span);
            }
            return;
        }
        if (type.form == Type::Named && program.enumerations) {
            if (const auto found = program.enumerations->find(type.name);
                found != program.enumerations->end() && v.bits >= 0 &&
                static_cast<size_t>(v.bits) < found->second->variants.size()) {
                const auto& en = *found->second;
                const size_t vi = static_cast<size_t>(v.bits);
                if (en.repr_type) {
                    const Wide val = en.variants[vi].has_discriminant
                                         ? en.variants[vi].discriminant_value
                                         : static_cast<Wide>(vi);
                    for (uint64_t b = 0; b < width && b < 32; ++b) {
                        g.image[offset + b] =
                            static_cast<char>(static_cast<unsigned>(val >> (8 * b)) & 0xFFU);
                    }
                    return;
                }
                for (uint64_t b = 0; b < 4; ++b) {
                    g.image[offset + b] =
                        static_cast<char>((static_cast<uint32_t>(vi) >> (8 * b)) & 0xFFU);
                }
                const auto& fields = en.variants[vi].fields;
                for (size_t i = 0; i < v.parts.size() && i < fields.size(); ++i) {
                    static_const_value(v.parts[i], fields[i].type,
                                       offset + lowering::FieldOffset(types, *laid, {1 + vi, i}),
                                       g, span);
                }
                return;
            }
        }
        if (type.form == Type::Named && program.structures) {
            if (const auto found = program.structures->find(type.name);
                found != program.structures->end() && !found->second->c_union &&
                v.parts.size() == found->second->fields.size()) {
                const auto& fields = found->second->fields;
                for (size_t i = 0; i < fields.size(); ++i) {
                    static_const_value(v.parts[i], fields[i].type,
                                       offset + lowering::FieldOffset(types, *laid, {i}), g, span);
                }
                return;
            }
        }
        s.fail("E0862", "static initializer: a `const fn` result holds a value no constant can",
               span);
    }
    // Writes the constant `init` of `type` into `g.image` at `offset`, evaluating literals,
    // composite constants, and checked `const fn` initializers uniformly via `const_eval`.
    void static_image(E& init, const Type& type, uint64_t offset, GlobalDeclaration& g) {
        if (static_aggregate(init, type, offset, g)) {
            return;
        }
        if (init->kind == Expr::Call) {
            const bool saved_repeat = repeat_in_static_or_const;
            repeat_in_static_or_const = true;
            try {
                expression(init, type);
            } catch (...) {
                repeat_in_static_or_const = saved_repeat;
                throw;
            }
            repeat_in_static_or_const = saved_repeat;
            if (calls_const_fn(*init)) {
                auto hooks = const_generics();
                hooks.allow_uninit_raw = true;
                const auto outcome = const_eval::expression(
                    *init, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
                if (!outcome.error.empty()) {
                    s.fail("E0835", "static initializer: " + outcome.error,
                           outcome.at.end > outcome.at.start ? outcome.at : init->span);
                }
                if (outcome.full) {
                    static_const_value(*outcome.full, type, offset, g, init->span);
                    return;
                }
                if (outcome.value) {
                    static_const_value(const_eval::Value{*outcome.value}, type, offset, g,
                                       init->span);
                    return;
                }
            }
            s.fail("E0862",
                   "static initializer is not constant; use literals, const items, or `const fn` "
                   "calls",
                   init->span);
        }
        if (composite_value(*init)) {
            s.fail("E0901",
                   "this static initializer is not implemented yet; use scalars, const items, "
                   "struct / array literals of them, or a `const fn` constructor",
                   init->span);
        }
        constant_initializer = true;
        expression(init, type);
        constant_initializer = false;
        if (static_aggregate(init, type, offset, g, false)) {
            return;
        }
        if (init->kind == Expr::Null && type.null_niche()) {
            return; // H4.2c: a niche None is one null (all-zero) word
        }
        lowering::IrTypes types;
        std::set<std::string> open;
        const auto laid = CheckedIrShape(types, program, type, open);
        const uint64_t width = laid ? types.alloc_size(*laid) : 0;
        if (offset + width > g.image.size()) {
            s.fail("E0862", "static initializer does not fit its type", init->span);
        }
        if (init->constant) {
            const Wide value = *init->constant;
            for (uint64_t i = 0; i < width && i < 32; ++i) {
                g.image[offset + i] =
                    static_cast<char>(static_cast<unsigned>(value >> (8 * i)) & 0xFFU);
            }
        } else if (init->floating_constant) {
            const double value = *init->floating_constant;
            if (width == 4) {
                const auto narrow = static_cast<float>(value);
                std::memcpy(g.image.data() + offset, &narrow, sizeof narrow);
            } else if (width == 8) {
                std::memcpy(g.image.data() + offset, &value, sizeof value);
            }
        } else {
            s.fail("E0862",
                   "static initializer is not constant; use literals, const items, or `const fn` "
                   "calls",
                   init->span);
        }
    }
    void constant(Constant& c) {
        annotations::DeprecationInfo dep_info;
        const bool self_dep =
            unit.source && annotations::ParseLeadingDeprecation(unit.source->text, c.span.start,
                                                                  c.span.end, dep_info);
        const DeprecatedSuppressGuard dep_guard(self_dep);
        if (functions.contains(c.name)) {
            s.fail("E0101", "constant conflicts with function '" + c.name + "'", c.span);
        }
        c.type = ResolveType(program, unit, c.type, c.span);
        if (static_view_literal(c)) {
            // RF1.c (D1029): static read-only data; each use is the literal itself.
            constant_initializer = true;
            expression(c.expr, c.type);
            constant_initializer = false;
            if (c.expr->type != c.type) {
                s.fail("E0102",
                       "constant '" + c.name + "' has type `" + display_type(c.type) +
                           "` but its literal is `" + display_type(c.expr->type) + "`",
                       c.expr->span);
            }
            c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
            symbols_.RecordConstant(c);
            scopes.Current()[c.name].link_name = c.link_name;
            scopes.Current()[c.name].view = &c;
            return;
        }
        if (c.type.contains_ref_struct()) {
            diagnostic_rules::fail(s, diagnostic_rules::storage_global_ref_struct, c.span,
                                   "a ref struct cannot be stored in a global" +
                                       BorrowedInstanceNote(program, c.type),
                                   "declare-global",
                                   "Store an owned value and borrow it locally when needed.",
                                   c.name);
        } else if (c.type.contains_borrow()) {
            diagnostic_rules::fail(
                s, diagnostic_rules::storage_global_borrow, c.span,
                "borrowed references cannot be stored in globals", "declare-global",
                "Store an owned value and borrow it locally when needed.", c.name);
        }
        // PF1.c (P-007): an array / struct literal of constants, checked late (struct fields
        // resolved); each use is a copy of the checked tree (composite_use).
        if (c.late && (composite_constant(c) || c.expr->kind == Expr::Name) &&
            (c.type.form == Type::Array || c.type.form == Type::Optional ||
             (c.type.form == Type::Named && c.type.bits() == 0))) {
            constant_initializer = true;
            expression(c.expr, c.type);
            constant_initializer = false;
            if (!composite_constant(c)) { // `const B: S = A` with A no composite constant
                s.fail("E0901",
                       "constant requires a scalar constant expression; a composite constant "
                       "needs an array / struct literal",
                       c.span);
            }
            if (const Expr* bad = non_constant_element(*c.expr)) {
                s.fail("E0901",
                       "composite constant element is not a constant; use literals, const "
                       "items and array / struct literals of them",
                       bad->span);
            }
            c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
            symbols_.RecordConstant(c);
            scopes.Current()[c.name].link_name = c.link_name;
            scopes.Current()[c.name].composite = &c;
            return;
        }
        // L-7 slice 4b: a struct / array constant a const fn computes becomes the same checked
        // literal tree a PF1.c composite constant holds (each use copies it, importers too).
        if (call_names.contains(c.name) &&
            (c.type.form == Type::Array || c.type.form == Type::Optional ||
             (c.type.form == Type::Named && c.type.bits() == 0))) {
            expression(c.expr, c.type);
            const auto hooks = const_generics();
            const auto outcome = const_eval::expression(
                *c.expr, [&](const Expr& call) { return const_callee(call, false); }, &hooks);
            if (!outcome.error.empty()) {
                s.fail("E0835", "constant '" + c.name + "': " + outcome.error,
                       outcome.at.end > outcome.at.start ? outcome.at : c.expr->span);
            }
            c.expr = constant_tree(*outcome.full, c.type, c.expr->span);
            if (const Expr* bad = non_constant_element(*c.expr)) {
                s.fail("E0901",
                       "constant '" + c.name +
                           "': a const fn result holds a value no constant "
                           "can (scalars, structs and arrays of them)",
                       bad->span);
            }
            c.symbol = symbols_.Bind(c.name, c.type, false, c.span);
            symbols_.RecordConstant(c);
            scopes.Current()[c.name].link_name = c.link_name;
            scopes.Current()[c.name].composite = &c;
            return;
        }
        // Other composite values (a heap `new`, a literal inside a scalar expression) stay
        // unsupported in constants.
        if (c.type.form != Type::Named || c.type.bits() == 0 ||
            (composite_value(*c.expr) && !holds_layout_query(*c.expr) &&
             !call_names.contains(c.name))) { // L-7 s4b: `sum([1, 2])` runs in the Machine
            s.fail("E0901",
                   "constant requires a scalar constant expression; composite constants are "
                   "not implemented",
                   c.span);
        }
        // L-7 slice 3: an initializer calling a const fn checks as ordinary code (its calls
        // resolve), then the interpreter runs it.
        const bool calls = call_names.contains(c.name);
        constant_initializer = !calls;
        expression(c.expr, c.type);
        constant_initializer = false;
        if (calls) {
            run_const_calls(c.expr, "constant '" + c.name + "'", true);
        }
        if (!c.expr->constant && !c.expr->floating_constant) {
            s.fail("E0901",
                   "constant requires a scalar constant expression; function evaluation is not "
                   "implemented",
                   c.span);
        }
        c.symbol = symbols_.Bind(c.name, c.type, false, c.span, c.expr->constant, c.expr->floating_constant);
        symbols_.RecordConstant(c);
        scopes.Current()[c.name].link_name = c.link_name;
    }
    const std::vector<ConstForReq>& const_for_reqs() const {
        return fn_const_for_reqs;
    }
    const std::vector<StaticAssertReq>& static_assert_reqs() const {
        return fn_static_assert_reqs;
    }
    const std::vector<ConcreteGenericCall>& concrete_calls() const {
        return concrete_generic_calls;
    }
    const std::vector<GenericCallEdge>& generic_edges() const {
        return generic_call_edges;
    }
    void check_void_calls() {
        value_requirements.publish();
        for (const auto& site : void_calls) {
            recover(s, [&] {
                const auto& call = *site.call;
                for (size_t i = 0; i < call.args.size(); ++i) {
                    const auto& req = call.generic->generics[i].requires_value;
                    if (req && call.args[i].name == "void") {
                        const auto* callback = site.CallbackFor(i);
                        const VoidResultUse context(program, s, callback ? callback->use : site.use,
                                                    callback ? callback->bound : nullptr,
                                                    site.declaration);
                        VoidResultUse::Fail(program, *req->unit->source, req->span, req->kind);
                    }
                }
            });
        }
    }
    void check_bench_signature(const Function& f) {
        if (f.parameters.size() != 1 || f.parameters[0].type.form != Type::MutableReference ||
            !f.parameters[0].type.element || f.parameters[0].type.element->form != Type::Named) {
            s.fail("E0880", "a bench takes one parameter `(b: &mut std::test::Bencher)`", f.span);
        }
        if (!program.is_lang_item(LangItem::Bencher, *f.parameters[0].type.element)) {
            s.fail("E0880", "a bench parameter must have type `&mut std::test::Bencher`",
                   f.parameters[0].span);
        }
    }
    bool run_single_body_serial(Function& f, bool focused) {
        if (ClosureNeedsInference(f) || checked_closures.contains(f.name)) {
            return true; // Checked at the literal, after rewriting any captures.
        }
        if (f.builtin && !unit.shipped_std) {
            s.fail("E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.span);
        }
        if (!unit.shipped_std) {
            for (const auto& a : f.annotations) {
                if (a.space == "runtime" && a.name == "print") {
                    s.fail("E0801", "@runtime::print attaches to fn declarations in shipped std",
                           a.span);
                }
            }
        }
        if (!f.target_features.empty()) {
            recover(s, [&] { target_feature_declaration(f); });
        }
        if (f.bench && !f.poisoned) {
            check_bench_signature(f);
        }
        if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
            return true; // R6a.1: an `extern C fn` (or a builtin) has no body to check
        }
        if (unit.shipped_std && f.lazy_body.end != 0) {
            return true; // L5.3 Part 2: declaration-only std body left unparsed
        }
        if (focused && !f.const_fn &&
            !(f.body && f.body->span.start <= *program.resolutions->probe_focus &&
              *program.resolutions->probe_focus <= f.body->span.end)) {
            ++program.resolutions->probe_bodies_skipped;
            return true;
        }
        auto* const summaries = program.body_summaries;
        const bool plain = summaries && SummaryPlainFunction(f);
        if (plain && f.summary_skipped) {
            return true;
        }
        const uint64_t reg_start = plain ? registry_effect_mark(program) : 0;
        const uint64_t fx_start = plain ? program.body_effects : 0;
        const auto reports = s.diagnostics.size() + s.warnings.size();
        struct PlainBodyScope {
            BodySummaries* summaries = nullptr;
            PlainBodyScope(BodySummaries* bs, bool active, const std::string& fn_link) {
                if (!active) {
                    return;
                }
                summaries = bs;
                summaries->pending_effects.clear();
                summaries->current_plain_fn = fn_link;
                summaries->capture_failed = fn_link.empty();
                summaries->effect_scope_depth = 0;
                summaries->scope_entry_reg = 0;
                summaries->scope_reg_delta = 0;
                summaries->recording_plain = true;
                if (summaries->trace) {
                    summaries->active_effects = {};
                }
            }
            ~PlainBodyScope() {
                if (summaries) {
                    summaries->recording_plain = false;
                    summaries->current_plain_fn.clear();
                }
            }
        } plain_scope(summaries, plain, f.link_name);
        const Unwind restore(*this);
        const bool checked = recover(s, [&] { body(f); });
        if (f.const_fn && checked) {
            recover(s, [&] { const_fn_subset(f); });
        }
        if (plain && summaries->current < summaries->tainted.size()) {
            const uint64_t reg_delta = registry_effect_mark(program) - reg_start;
            const uint64_t non_replayable = program.body_effects - fx_start;
            const size_t report_delta = (s.diagnostics.size() + s.warnings.size()) - reports;
            const bool untracked_registry = (reg_delta != summaries->scope_reg_delta) &&
                                            non_replayable == 0 && report_delta == 0 && checked &&
                                            !summaries->capture_failed;
            if (untracked_registry && options_.verify_summary_effects) {
                throw std::logic_error("internal error: untracked body effect in plain function '" +
                                       f.link_name + "'");
            }
            const bool committed = !untracked_registry && non_replayable == 0 &&
                                   report_delta == 0 && checked && !summaries->capture_failed &&
                                   summaries->CommitPendingEffects(summaries->current);
            if (!committed) {
                summaries->pending_effects.clear();
                summaries->tainted[summaries->current] = 1;
                if (summaries->trace) {
                    auto effects = summaries->active_effects;
                    if (report_delta != 0) {
                        effects.Add(SummaryEffect::kDiagnostic);
                    }
                    if (untracked_registry || !effects.kinds.any()) {
                        effects.Add(SummaryEffect::kRegistry);
                    }
                    summaries->observations[summaries->current].Record(f, effects);
                }
            }
        }
        return checked;
    }

    void run_serial_prefix(bool executable) {
        if (executable) {
            recover(s, [&] {
                auto it = functions.find("main");
                if (it == functions.end()) {
                    s.fail("E0107",
                           "executable requires fn main() or fn main(): <integer> (either may add "
                           "fails E)",
                           {0, 0});
                }
                auto& f = *it->second;
                if (f.poisoned) {
                    throw Poisoned{};
                }
                const bool status = f.result.form == Type::Named && f.result.integer();
                if (!f.parameters.empty() || !f.generics.empty() ||
                    (f.result.name != "void" && !status)) {
                    s.fail("E0107",
                           "main must take no parameters and return void or an integer type "
                           "(either may add fails E)",
                           f.span);
                }
            });
        }
        std::vector<Function*> const_fns;
        for (auto& f : module.functions) {
            if (f.const_fn) {
                const_fns.push_back(&f);
                if (!f.link_name.empty()) {
                    program.const_functions[f.link_name] = &f;
                }
            }
        }
        const auto target_mask_text = [](uint8_t mask) {
            static constexpr std::array<std::pair<uint8_t, std::string_view>, 5> labels = {{
                {1U << 0, "struct"},
                {1U << 1, "enum"},
                {1U << 2, "field"},
                {1U << 3, "variant"},
                {1U << 4, "fn"},
            }};
            std::string out;
            for (const auto& [bit, label] : labels) {
                if ((mask & bit) != 0) {
                    if (!out.empty()) {
                        out += ", ";
                    }
                    out += label;
                }
            }
            return out;
        };
        const bool focused = focused_cursor();
        const auto check_body = [&](Function& f) { (void)run_single_body_serial(f, focused); };
        auto has_meta_stmt_or_call = [&](const auto& self_expr, const Expr& ex) -> bool {
            if (const auto mb = meta_builtin_name(ex.text);
                mb && (*mb == "of" || *mb == "annotation" || *mb == "has_annotation")) {
                return true;
            }
            if (ex.kind == Expr::PointerMethod &&
                (ex.text == "meta_fn_annotation" || ex.text == "meta_fn_has_annotation")) {
                return true;
            }
            for (const auto& a : ex.args) {
                if (a && self_expr(self_expr, *a)) {
                    return true;
                }
            }
            for (const auto& arm : ex.arms) {
                for (const E* p : {&arm->guard, &arm->expr}) {
                    if (*p && self_expr(self_expr, **p)) {
                        return true;
                    }
                }
            }
            return false;
        };
        auto has_meta_stmt = [&](const auto& self_stmt, const Stmt& st) -> bool {
            if (st.kind == Stmt::ConstFor) {
                return true;
            }
            for (const E* p : {&st.expr, &st.condition, &st.place}) {
                if (*p && has_meta_stmt_or_call(has_meta_stmt_or_call, **p)) {
                    return true;
                }
            }
            if (st.expr) {
                for (const auto& arm : st.expr->arms) {
                    if (arm->body && self_stmt(self_stmt, *arm->body)) {
                        return true;
                    }
                }
            }
            for (const auto& child : st.statements) {
                if (child && self_stmt(self_stmt, *child)) {
                    return true;
                }
            }
            for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
                if (*child && self_stmt(self_stmt, **child)) {
                    return true;
                }
            }
            return false;
        };
        const std::vector<std::pair<Function*, Constant*>> order = const_order(const_fns);
        std::unordered_set<const Constant*> deferred_constants;
        if (!order.empty()) {
            std::unordered_set<std::string> meta_const_fns;
            for (const Function* cf : const_fns) {
                if (cf->body && has_meta_stmt(has_meta_stmt, *cf->body)) {
                    meta_const_fns.insert(cf->name);
                }
            }
            // Transitive closure over calls between const_fns.
            for (bool grew = !meta_const_fns.empty(); grew;) {
                grew = false;
                for (const Function* cf : const_fns) {
                    if (meta_const_fns.contains(cf->name) || !cf->body) {
                        continue;
                    }
                    std::vector<std::string> calls, names;
                    spelled(*cf->body, calls, names);
                    for (const std::string& callee : calls) {
                        if (meta_const_fns.contains(callee)) {
                            meta_const_fns.insert(cf->name);
                            grew = true;
                            break;
                        }
                    }
                }
            }
            std::unordered_set<std::string> deferred_names;
            for (bool grew = true; grew;) {
                grew = false;
                for (const auto& [next, constant] : order) {
                    if (!constant || deferred_constants.contains(constant)) {
                        continue;
                    }
                    bool needs_ua = has_meta_stmt_or_call(has_meta_stmt_or_call, *constant->expr);
                    if (!needs_ua) {
                        std::vector<std::string> calls, names;
                        spelled(*constant->expr, calls, names);
                        for (const auto& c : calls) {
                            if (meta_const_fns.contains(c)) {
                                needs_ua = true;
                                break;
                            }
                            if (const auto found_fn = functions.find(c);
                                found_fn != functions.end() && found_fn->second->body &&
                                has_meta_stmt(has_meta_stmt, *found_fn->second->body)) {
                                needs_ua = true;
                                break;
                            }
                            if (const auto sel = FindModuleMember(program, unit, c)) {
                                for (const auto& rf : sel->first->functions) {
                                    if (rf.name == sel->second && rf.body &&
                                        has_meta_stmt(has_meta_stmt, *rf.body)) {
                                        needs_ua = true;
                                        break;
                                    }
                                }
                            }
                            if (needs_ua) {
                                break;
                            }
                        }
                        for (const auto& n : names) {
                            if (deferred_names.contains(n.substr(0, n.find('.')))) {
                                needs_ua = true;
                                break;
                            }
                        }
                    }
                    if (needs_ua) {
                        deferred_constants.insert(constant);
                        deferred_names.insert(constant->name);
                        grew = true;
                    }
                }
            }
            for (const auto& [next, constant] : order) {
                if (next) {
                    check_body(*next);
                } else if (!deferred_constants.contains(constant)) {
                    const Unwind restore(*this);
                    check_constant(*constant);
                }
            }
        }
        check_user_annotations(target_mask_text);
        user_annotations_checked = true;
        // UA: instances made before this point copied the unchecked lists: copy them again.
        bool any_struct_ua = false;
        for (const auto& st : module.structures) {
            if (!st.generics.empty() && !st.user_annotations.empty()) {
                any_struct_ua = true;
                break;
            }
            if (!st.generics.empty()) {
                for (const auto& fl : st.fields) {
                    if (!fl.user_annotations.empty()) {
                        any_struct_ua = true;
                        break;
                    }
                }
                if (any_struct_ua) {
                    break;
                }
            }
        }
        if (any_struct_ua) {
            for (auto& instance : program.structure_instances) {
                if (instance->instance_of && instance->instance_of->module_name == module.name) {
                    CopyInstanceAnnotations(*instance, *instance->instance_of);
                }
            }
        }
        bool any_enum_ua = false;
        for (const auto& en : module.enumerations) {
            if (!en.generics.empty() && !en.user_annotations.empty()) {
                any_enum_ua = true;
                break;
            }
            if (!en.generics.empty()) {
                for (const auto& v : en.variants) {
                    if (!v.user_annotations.empty()) {
                        any_enum_ua = true;
                        break;
                    }
                    for (const auto& fl : v.fields) {
                        if (!fl.user_annotations.empty()) {
                            any_enum_ua = true;
                            break;
                        }
                    }
                    if (any_enum_ua) {
                        break;
                    }
                }
                if (any_enum_ua) {
                    break;
                }
            }
        }
        if (any_enum_ua) {
            for (auto& instance : program.enumeration_instances) {
                if (instance->instance_of && instance->instance_of->module_name == module.name) {
                    CopyInstanceAnnotations(*instance, *instance->instance_of);
                }
            }
        }
        // Fold concrete meta annotation queries that appeared in const_fn bodies before
        // check_user_annotations ran so runtime calls to non-generic const fns work cleanly.
        auto resolve_deferred_expr = [&](const auto& self_ex, E& ex) -> void {
            if (!ex) {
                return;
            }
            for (auto& a : ex->args) {
                self_ex(self_ex, a);
            }
            for (auto& arm : ex->arms) {
                self_ex(self_ex, arm->guard);
                self_ex(self_ex, arm->expr);
            }
            if (ex->kind == Expr::PointerMethod &&
                (ex->text == "meta_fn_annotation" || ex->text == "meta_fn_has_annotation") &&
                !TypeMentionsParameter(ex->cast_type)) {
                for (const auto& u : program.units) {
                    for (const auto& fn_item : u->module.functions) {
                        if (fn_item.link_name == ex->link_name) {
                            const Type ann_copy = ex->cast_type;
                            fold_meta_fn_query(ex, ex->text == "meta_fn_has_annotation", fn_item,
                                               ann_copy);
                            return;
                        }
                    }
                }
            }
            if (ex->kind == Expr::Call && ex->instance_call && ex->instance_call->generic &&
                ex->instance_call->generic->builtin) {
                if (program.builtin_family(*ex->instance_call->generic) == BuiltinFamily::Meta &&
                    (ex->instance_call->generic->name == "Type.annotation" ||
                     ex->instance_call->generic->name == "Type.has") &&
                    !ex->args.empty() && ex->instance_call->args.size() >= 2) {
                    const auto recv = program.structures->find(ex->args[0]->type.name.str());
                    if (recv != program.structures->end() && !recv->second->instance_args.empty()) {
                        const Type target = recv->second->instance_args[0];
                        const Type ann = ex->instance_call->args[1];
                        if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann)) {
                            fold_meta_type_query(ex, ex->instance_call->generic->name, target,
                                                 &ann);
                        }
                    }
                }
            }
        };
        auto resolve_deferred_stmt = [&](const auto& self_st, Stmt& st) -> void {
            for (E* p : {&st.expr, &st.condition, &st.place}) {
                if (*p) {
                    resolve_deferred_expr(resolve_deferred_expr, *p);
                }
            }
            if (st.expr) {
                for (auto& arm : st.expr->arms) {
                    if (arm->body) {
                        self_st(self_st, *arm->body);
                    }
                }
            }
            for (auto& child : st.statements) {
                if (child) {
                    self_st(self_st, *child);
                }
            }
            for (S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
                if (*child) {
                    self_st(self_st, **child);
                }
            }
        };
        for (Function* cf : const_fns) {
            if (cf->body) {
                resolve_deferred_stmt(resolve_deferred_stmt, *cf->body);
            }
        }
        for (const auto& [next, constant] : order) {
            if (!next && deferred_constants.contains(constant)) {
                const Unwind restore(*this);
                check_constant(*constant);
            }
        }
        for (auto& g : module.globals) {
            if (g.is_static && !g.poisoned && !recover(s, [&] {
                    const Unwind restore(*this);
                    static_value(g);
                })) {
                g.poisoned = true;
            }
        }
        (void)reexport_homes();
    }

    void run_post_bodies(bool focused) {
        for (auto& f : module.functions) {
            if (!f.const_fn && f.closure) {
                (void)run_single_body_serial(f, focused);
            }
        }
        if (!focused) {
            for (auto& assertion : module.static_asserts) {
                const Unwind restore(*this);
                recover(s, [&] { static_assertion(assertion.expr, true); });
            }
        }
    }

    void run(bool executable) {
        run_serial_prefix(executable);
        const bool focused = focused_cursor();
        for (auto& f : module.functions) {
            if (!f.const_fn && !f.closure) {
                (void)run_single_body_serial(f, focused);
            }
        }
        for (auto& fp : module.synthesized_methods) {
            if (fp->default_body_template && !fp->const_fn) {
                (void)run_single_body_serial(*fp, focused);
            }
        }
        run_post_bodies(focused);
    }

    static WorkerOutcome run_speculative_worker(Checker& parent, Function& orig,
                                                bool is_synthesized, BodyResult& br) {
        WorkerOutcome out;
        if (orig.const_fn || orig.closure || (is_synthesized && !orig.default_body_template)) {
            out.skipped = true;
            return out;
        }
        if (orig.poisoned || orig.partial_body || orig.c_abi == Function::CAbi::Extern ||
            (orig.builtin && parent.unit.shipped_std) ||
            (parent.unit.shipped_std && orig.lazy_body.end != 0) || orig.summary_skipped) {
            out.skipped = true;
            return out;
        }

        Source worker_source;
        worker_source.path = parent.s.path;
        worker_source.text = parent.s.text;
        worker_source.line_starts = parent.s.line_starts;
        worker_source.indexed_size = parent.s.indexed_size;

        // A speculative attempt publishes its local count only with its accepted result.
        uint64_t bodies_checked = 0;
        Checker worker(parent.program, parent.unit, parent.options_, worker_source, &bodies_checked);
        worker.init_worker_from(parent);

        auto draft = CloneFunctionForBody(orig);
        auto* const summaries = parent.program.body_summaries;
        const bool plain = summaries && SummaryPlainFunction(orig);
        out.plain = plain;

        BodyCheckContext ctx;
        ctx.program = &parent.program;
        ctx.unit = &parent.unit;
        ctx.task_source = &worker_source;
        ctx.result = &br;
        ctx.canonical_fn = &orig;
        ctx.draft_fn = draft.get();
        ctx.speculative = true;
        ctx.checking_unit = &parent.unit;
        ctx.base_alias_result_positions = parent.program.alias_result_positions;
        if (plain) {
            ctx.recording_plain = true;
            ctx.current_plain_fn = orig.link_name;
            ctx.capture_failed = orig.link_name.empty();
            ctx.trace_effects = summaries->trace;
        }

        const ScopedWorkerContext ctx_guard(ctx);

        try {
            if (orig.builtin && !parent.unit.shipped_std) {
                worker_source.fail("E0801",
                                   "@runtime::builtin attaches to fn declarations in shipped std",
                                   orig.span);
            }
            if (!parent.unit.shipped_std) {
                for (const auto& a : orig.annotations) {
                    if (a.space == "runtime" && a.name == "print") {
                        worker_source.fail(
                            "E0801", "@runtime::print attaches to fn declarations in shipped std",
                            a.span);
                    }
                }
            }
            if (!orig.target_features.empty()) {
                recover(worker_source, [&] { worker.target_feature_declaration(orig); });
            }
            if (orig.bench && !orig.poisoned) {
                worker.check_bench_signature(orig);
            }
            const Unwind restore(worker);
            out.checked = recover(worker_source, [&] { worker.body(*draft); });
        } catch (const DeferBodyTask&) {
            br.diagnostics.clear();
            br.warnings.clear();
            br.effects.clear();
            br.instance_requests.clear();
            out.deferred = true;
            out.defer_non_instance = ctx.defer_non_instance;
            out.miss_request = std::move(ctx.miss_request);
            if (out.miss_request) {
                br.RecordInstance(*out.miss_request);
            }
            return out;
        } catch (const Stop&) {
            out.stopped = true;
        }

        br.telemetry.bodies_checked = bodies_checked;

        out.capture_failed = ctx.capture_failed;
        out.non_replayable_effects = ctx.non_replayable_effects;
        out.active_effects = ctx.active_effects;
        out.touched_non_root_structs = std::move(ctx.touched_non_root_structs);
        out.touched_non_root_enums = std::move(ctx.touched_non_root_enums);
        out.implicit_import_uses = std::move(ctx.implicit_import_uses);
        out.delta_alias_result_positions = ctx.delta_alias_result_positions;
        out.delta_root_result_positions = ctx.delta_root_result_positions;
        out.delta_std_result_positions = ctx.delta_std_result_positions;
        out.has_const_for = ctx.has_const_for;
        out.reclaim_failed = ctx.reclaim_failed;
        out.snapshot_reclaim_failed = ctx.snapshot_reclaim_failed;

        for (auto& r : worker.fn_const_for_reqs) {
            if (r.fn == draft.get()) {
                r.fn = &orig;
            }
        }
        for (auto& r : worker.fn_static_assert_reqs) {
            if (r.fn == draft.get()) {
                r.fn = &orig;
            }
        }
        for (auto& e : worker.generic_call_edges) {
            if (e.caller == draft.get()) {
                e.caller = &orig;
            }
        }
        for (auto& h : worker.default_self_equated_hits) {
            if (h.first == draft.get()) {
                h.first = &orig;
            }
        }

        out.const_for_reqs = std::move(worker.fn_const_for_reqs);
        out.static_assert_reqs = std::move(worker.fn_static_assert_reqs);
        out.concrete_calls = std::move(worker.concrete_generic_calls);
        out.generic_edges = std::move(worker.generic_call_edges);
        out.void_calls_out = std::move(worker.void_calls);
        out.self_hits = std::move(worker.default_self_equated_hits);
        out.draft = std::move(draft);

        out.diag_count = worker_source.diagnostics.size();
        out.warn_count = worker_source.warnings.size();
        for (auto& d : worker_source.diagnostics) {
            br.RecordDiagnostic(std::move(d));
        }
        for (auto& w : worker_source.warnings) {
            br.RecordWarning(std::move(w));
        }
        return out;
    }

    void commit_worker_outcome(Function& orig, WorkerOutcome& out, BodyResult& br,
                               bool commit_summary) {
        if (out.draft) {
            CommitFunctionDraft(orig, *out.draft, br.key.base_symbol, br.next_local_symbol, symbols_.SerialCursor());
        }
        if (bodies_checked_) {
            *bodies_checked_ += br.telemetry.bodies_checked;
        }
        ApplyWorkerState(program, unit, out);
        for (const Module* home : out.implicit_import_uses) {
            note_import_use(home);
        }
        for (auto& r : out.const_for_reqs) {
            fn_const_for_reqs.push_back(std::move(r));
        }
        for (auto& r : out.static_assert_reqs) {
            fn_static_assert_reqs.push_back(std::move(r));
        }
        for (auto& c : out.concrete_calls) {
            concrete_generic_calls.push_back(std::move(c));
        }
        const size_t first_edge = generic_call_edges.size();
        for (auto& e : out.generic_edges) {
            generic_call_edges.push_back(std::move(e));
        }
        if (!orig.generics.empty() && !program.navigating) {
            value_requirements.record(program, unit, orig,
                                      std::span(generic_call_edges).subspan(first_edge));
        }
        for (auto& v : out.void_calls_out) {
            void_calls.push_back(std::move(v));
        }
        for (auto& h : out.self_hits) {
            default_self_equated_hits.push_back(std::move(h));
        }
        if (commit_summary && out.plain && program.body_summaries) {
            auto* summaries = program.body_summaries;
            if (summaries->current < summaries->tainted.size()) {
                const size_t report_delta = out.diag_count + out.warn_count;
                const bool committed =
                    out.non_replayable_effects == 0 && report_delta == 0 && out.checked &&
                    !out.capture_failed && !out.stopped && [&] {
                        summaries->pending_effects = std::move(br.effects);
                        return summaries->CommitPendingEffects(summaries->current);
                    }();
                if (!committed) {
                    summaries->pending_effects.clear();
                    summaries->tainted[summaries->current] = 1;
                    if (summaries->trace) {
                        auto effects = out.active_effects;
                        if (report_delta != 0) {
                            effects.Add(SummaryEffect::kDiagnostic);
                        }
                        if (!effects.kinds.any()) {
                            effects.Add(SummaryEffect::kRegistry);
                        }
                        summaries->observations[summaries->current].Record(orig, effects);
                    }
                }
            }
            program.body_effects += out.non_replayable_effects;
        }
    }
    static void annotation_value_text(const const_eval::Value& v, const Type& type,
                                      const Program& program, std::ostringstream& out) {
        if (type.form == Type::Named) {
            if (type.name == "bool") {
                out << (v.bits != 0 ? "b1" : "b0");
                return;
            }
            if (type.character()) {
                out << 'c' << static_cast<uint32_t>(v.bits);
                return;
            }
            if (type.integer()) {
                out << 'i' << type.name << ':' << WideDecimal(v.bits);
                return;
            }
            if (type.floating()) {
                out << 'f' << type.name << ':' << floating_bits(const_eval::float_value(v.bits));
                return;
            }
            if (type.string_view()) {
                const std::string& sv = v.text ? *v.text : std::string();
                out << 't' << sv.size() << ':' << sv;
                return;
            }
            if (program.enumerations->contains(type.name)) {
                out << 'e' << type.name << ':' << WideDecimal(v.bits);
                return;
            }
            if (const auto st = program.structures->find(type.name);
                st != program.structures->end()) {
                const Structure& structure = *st->second;
                out << 's' << type.name << '{';
                for (size_t i = 0; i < structure.fields.size() && i < v.parts.size(); ++i) {
                    if (i > 0) {
                        out << ',';
                    }
                    out << structure.fields[i].name << '=';
                    annotation_value_text(v.parts[i], structure.fields[i].type, program, out);
                }
                out << '}';
                return;
            }
        }
        if (type.form == Type::Array && type.element) {
            out << 'a' << type.length << '[';
            for (size_t i = 0; i < v.parts.size(); ++i) {
                if (i > 0) {
                    out << ',';
                }
                annotation_value_text(v.parts[i], *type.element, program, out);
            }
            out << ']';
        }
    }
    static void annotation_display_text(const const_eval::Value& v, const Type& type,
                                        const Program& program, std::ostringstream& out) {
        if (type.form == Type::Named) {
            if (type.name == "bool") {
                out << (v.bits != 0 ? "true" : "false");
                return;
            }
            if (type.character()) {
                const uint32_t ch = static_cast<uint32_t>(v.bits);
                if (ch >= 0x20 && ch < 0x7f && ch != '\'' && ch != '\\') {
                    out << '\'' << static_cast<char>(ch) << '\'';
                } else {
                    out << "'\\u{" << std::hex << ch << std::dec << "}'";
                }
                return;
            }
            if (type.integer()) {
                out << WideDecimal(v.bits);
                return;
            }
            if (type.floating()) {
                out << const_eval::float_value(v.bits);
                return;
            }
            if (type.string_view()) {
                out << '"';
                if (v.text) {
                    for (const char ch : *v.text) {
                        const auto c = static_cast<unsigned char>(ch);
                        if (c == '"') {
                            out << "\\\"";
                        } else if (c == '\\') {
                            out << "\\\\";
                        } else if (c == '\n') {
                            out << "\\n";
                        } else if (c == '\r') {
                            out << "\\r";
                        } else if (c == '\t') {
                            out << "\\t";
                        } else {
                            out << ch;
                        }
                    }
                }
                out << '"';
                return;
            }
            if (const auto en = program.enumerations->find(type.name);
                en != program.enumerations->end()) {
                out << crux::display_type(type);
                const auto& variants = en->second->variants;
                if (v.bits >= 0 && v.bits < static_cast<Wide>(variants.size())) {
                    out << '.' << variants[static_cast<size_t>(v.bits)].name;
                }
                return;
            }
            if (const auto st = program.structures->find(type.name);
                st != program.structures->end()) {
                const Structure& structure = *st->second;
                out << crux::display_type(type) << " {";
                for (size_t i = 0; i < structure.fields.size() && i < v.parts.size(); ++i) {
                    out << (i == 0 ? " " : ", ") << structure.fields[i].name << ": ";
                    annotation_display_text(v.parts[i], structure.fields[i].type, program, out);
                }
                out << (v.parts.empty() ? "}" : " }");
                return;
            }
        }
        if (type.form == Type::Array && type.element) {
            out << '[';
            for (size_t i = 0; i < v.parts.size(); ++i) {
                if (i > 0) {
                    out << ", ";
                }
                annotation_display_text(v.parts[i], *type.element, program, out);
            }
            out << ']';
        }
    }
    template <typename MaskText> void check_user_annotations(const MaskText& mask_text) {
        const auto check_list = [&](std::vector<UserAnnotation>& list, uint8_t target_bit,
                                    std::string_view site_kind) {
            std::unordered_set<std::string> seen;
            for (auto& ua : list) {
                recover(s, [&] {
                    auto selected = FindModuleMember(program, unit, ua.path);
                    if (!selected) {
                        s.fail("E0801", "unknown annotation '@" + ua.path + "'", ua.path_span);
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
                        s.fail("E0801",
                               exists ? "'@" + ua.path + "' is not a `@meta::annotation` struct"
                                      : "unknown annotation '@" + ua.path + "'",
                               ua.path_span);
                    }
                    if (target_mod != &module && !target_struct->public_symbol) {
                        s.fail("E0111",
                               "annotation struct '" + target_struct->name +
                                   "' is private to module " + target_mod->name,
                               ua.path_span);
                    }
                    if (target_struct->poisoned) {
                        throw Poisoned{};
                    }
                    if (target_struct->meta_annotation_targets == 0) {
                        s.fail("E0801",
                               "'" + target_struct->name +
                                   "' is not declared with `@meta::annotation`",
                               ua.path_span);
                    }
                    if ((target_struct->meta_annotation_targets & target_bit) == 0) {
                        s.fail("E0801",
                               "'@" + ua.path + "' attaches to " +
                                   mask_text(target_struct->meta_annotation_targets) +
                                   ", not this " + std::string(site_kind),
                               ua.span);
                    }
                    const std::string canonical = target_mod->name + "." + target_struct->name;
                    if (!seen.insert(canonical).second) {
                        s.fail("E0803",
                               "repeated annotation '@" + ua.path + "' on this " +
                                   std::string(site_kind),
                               ua.span);
                    }
                    // Record LSP references for `@m::X` so definition/hover work even if init
                    // fails.
                    if (target_unit && !ua.segment_spans.empty()) {
                        if (ua.segment_spans.size() >= 2) {
                            Span mod_span{ua.segment_spans.front().start,
                                          ua.segment_spans[ua.segment_spans.size() - 2].end};
                            IndexLink(program, s, mod_span, describe_module(*target_unit));
                        }
                        IndexLink(program, s, ua.segment_spans.back(), describe(*target_unit, *target_struct));
                    }
                    if (!ua.init) {
                        return;
                    }
                    AstArenaPauseGuard pause;
                    auto checked_expr = crux::make_expr(std::move(*ua.init));
                    invalidate_hint_tree(*checked_expr);
                    const size_t before = s.diagnostics.size();
                    const Unwind restore(*this);
                    const bool ok =
                        recover(s, [&] { expression(checked_expr, target_struct->type); });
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
                        s.fail("E0802",
                               "annotation '@" + ua.path + "': " +
                                   (outcome.error.empty() ? "value is not a compile-time constant"
                                                          : outcome.error),
                               outcome.at.end > outcome.at.start ? outcome.at : ua.span);
                    }
                    E tree = constant_tree(*outcome.full, target_struct->type, ua.span);
                    if (const Expr* bad = non_constant_element(*tree)) {
                        s.fail("E0802",
                               "annotation '@" + ua.path +
                                   "' did not evaluate to a compile-time constant",
                               bad->span);
                    }
                    std::ostringstream canon_out, disp_out;
                    annotation_value_text(*outcome.full, target_struct->type, program, canon_out);
                    annotation_display_text(*outcome.full, target_struct->type, program, disp_out);
                    ua.resolved_struct = canonical;
                    ua.canonical_value = canon_out.str();
                    ua.display_value = disp_out.str();
                    ua.evaluated = to_shared_expr(std::move(tree));
                });
            }
        };
        for (auto& structure : module.structures) {
            if (!structure.user_annotations.empty()) {
                check_list(structure.user_annotations, 1U << 0, "struct");
            }
            for (auto& f : structure.fields) {
                if (!f.user_annotations.empty()) {
                    check_list(f.user_annotations, 1U << 2, "field");
                }
            }
        }
        for (auto& enumeration : module.enumerations) {
            if (!enumeration.user_annotations.empty()) {
                check_list(enumeration.user_annotations, 1U << 1, "enum");
            }
            for (auto& variant : enumeration.variants) {
                if (variant.inactive) {
                    continue;
                }
                if (!variant.user_annotations.empty()) {
                    check_list(variant.user_annotations, 1U << 3, "variant");
                }
                for (auto& f : variant.fields) {
                    if (!f.user_annotations.empty()) {
                        check_list(f.user_annotations, 1U << 2, "field");
                    }
                }
            }
        }
        for (auto& f : module.functions) {
            if (!f.poisoned && f.destructor_target.empty() && !f.user_annotations.empty()) {
                check_list(f.user_annotations, 1U << 4, "fn");
            }
        }
    }
    void body(Function& f) {
        const DeprecatedSuppressGuard dep_guard(FindDeprecation(f.annotations).has_value());
        const void* owner_decl = nullptr;
        if (f.method_type && f.method_type->form == Type::Named) {
            if (auto st = program.structures->find(f.method_type->name);
                st != program.structures->end()) {
                owner_decl = st->second->instance_of ? st->second->instance_of : st->second;
            } else if (auto en = program.enumerations->find(f.method_type->name);
                       en != program.enumerations->end()) {
                owner_decl = en->second->instance_of ? en->second->instance_of : en->second;
            }
        }
        const DeprecatedOwnerGuard owner_guard(owner_decl);
        // R4d d3: a capturing closure's body checks only after its literal rewrote it (the
        // enclosing body runs first); a literal that never checked has reported its error.
        if (f.closure && !f.closure_rewritten) {
            if (!f.closure_scanned) {
                std::vector<std::string> rebound;
                f.closure_scanned = true;
                ScanClosure(f, rebound, [&](const std::string& inner) {
                    return capturing_closure(inner, f.span);
                });
            }
            if (!f.closure_captures.empty()) {
                return;
            }
        }
        // D115: a generic body checks once, here, with its parameters opaque.
        if (bodies_checked_) {
            ++*bodies_checked_;
        }
        const TypeParameters generic_scope(program, f);
        scope_floor = scopes.Size();
        scopes.Push();
        result = f.result;
        current_function = &f;
        struct SelfEqGuard {
            std::unordered_set<std::string>& set;
            std::unordered_set<std::string> prev;
            SelfEqGuard(std::unordered_set<std::string>& s, std::unordered_set<std::string> next)
                : set(s), prev(std::move(s)) {
                set = std::move(next);
            }
            ~SelfEqGuard() {
                set = std::move(prev);
            }
        } self_eq_guard(default_self_eq_params,
                        canonical_current_fn(&f)->default_body_template
                            ? default_interface_self_params(unit, *canonical_current_fn(&f))
                            : std::unordered_set<std::string>{});
        if (f.async_function && !f.async_op &&
            !(f.closure && (f.infer_closure_result ||
                            (f.result.form == Type::Named && f.result.name.empty())))) {
            async_signature(f);
        }
        // An unsafe fn body is not an unsafe block (D556); the caller's depth comes back after.
        const DepthRestore depth(unsafe_depth, 0);
        for (auto& p : f.parameters) {
            p.symbol = symbols_.Bind(p.name, p.type, p.mutable_binding, p.span);
        }
        const auto first_edge = generic_call_edges.size();
        bool returns = statement(*f.body, false);
        if (f.async_function && f.closure && !f.async_op) {
            if (f.result.form == Type::Named && f.result.name.empty()) {
                f.result = canonical_type("void");
            }
            async_signature(f);
        }
        current_function = nullptr;
        if (!f.generics.empty() && !program.navigating && !active_body_ctx) {
            value_requirements.record(program, unit, f,
                                      std::span(generic_call_edges).subspan(first_edge));
        }
        if (f.never_result && !returns) {
            s.fail("E0815",
                   "a `never` function can reach the end of its body; end every path in a call to "
                   "a `never` function or a literal while (true) without break",
                   f.span);
        }
        if (f.result.name != "void" && !returns) {
            s.fail("E0108",
                   "non-void function must return on every path (only a literal while "
                   "(true) without break never completes)",
                   f.span);
        }
        scopes.Pop();
    }

  public:
    // Phase 7A: Prepare a fresh Checker on an already-checked unit whose declarations, constants,
    // globals, and annotations are unchanged, so only its plain function bodies need rechecking.
    void prepare_for_body_recheck() {
        register_functions();
        auto& scope = scopes.ModuleScope();
        for (const auto& c : module.constants) {
            if (c.symbol >= 0 && c.symbol >= symbols_.NextId()) {
                symbols_.SerialCursor() = c.symbol + 1;
            }
            if (c.poisoned) {
                scope[c.name] = {c.type, -1, false, {}, {}, c.link_name, true};
                continue;
            }
            if (c.symbol >= 0) {
                symbols_.RecordConstant(c);
            }
            Binding b;
            b.type = c.type;
            b.id = c.symbol;
            b.mut = false;
            b.link_name = c.link_name;
            if (c.expr && static_view_literal(c)) {
                b.view = &c;
            } else if (c.expr && composite_constant(c)) {
                b.composite = &c;
            } else if (c.expr) {
                b.constant = c.expr->constant;
                b.floating_constant = c.expr->floating_constant;
            }
            scope[c.name] = std::move(b);
        }
        for (const auto& g : module.globals) {
            if (g.poisoned) {
                continue;
            }
            if (g.c_extern) {
                recover(s, [&] { symbols_.BindForeign(g); });
            } else if (g.is_static) {
                recover(s, [&] { symbols_.BindStatic(g, g.name, g.span); });
            }
        }
        for (const auto& [name, symbol] : unit.imported_symbols) {
            if (symbol.kind != Unit::ImportedSymbol::Static) {
                continue;
            }
            for (const auto& g : program.units[symbol.unit]->module.globals) {
                if (g.is_static && g.name == symbol.name && !g.poisoned) {
                    recover(s, [&] { symbols_.BindStatic(g, name, symbol.import_span); });
                }
            }
        }
        user_annotations_checked = true;
    }

    void check_plain_body(Function& f) {
        if (f.builtin && !unit.shipped_std) {
            s.fail("E0801", "@runtime::builtin attaches to fn declarations in shipped std", f.span);
        }
        if (!unit.shipped_std) {
            for (const auto& a : f.annotations) {
                if (a.space == "runtime" && a.name == "print") {
                    s.fail("E0801", "@runtime::print attaches to fn declarations in shipped std",
                           a.span);
                }
            }
        }
        if (!f.target_features.empty()) {
            recover(s, [&] { target_feature_declaration(f); });
        }
        if (f.bench && !f.poisoned) {
            check_bench_signature(f);
        }
        if (f.poisoned || f.partial_body || f.c_abi == Function::CAbi::Extern || f.builtin) {
            return;
        }
        if (unit.shipped_std && f.lazy_body.end != 0) {
            return; // L5.3 Part 2: declaration-only std body left unparsed
        }
        const Unwind restore(*this);
        recover(s, [&] { body(f); });
    }
};
namespace {
} // namespace
// The semantic phases of check(), in order. Each walks every unit (declaration order or
// dependency order) before the next starts.
class Phases {
    Program& program;
    const PassReport* report_;
    const SemanticOptions options_;
    bool executable;
    const PhaseUnits phase_units;
    LexicalBinders lexical_binders;
    std::vector<std::unique_ptr<Checker>> checkers;
    DeclarationRecovery recovery_;
    CSymbolTable c_symbols;
  public:
    void propagate() { recovery_.Propagate(program); }
    Phases(Program& program, bool executable, CheckScope scope, SemanticOptions options,
           const PassReport* report)
        : program(program), report_(report), options_(options), executable(executable),
          phase_units(program, scope),
          checkers(program.units.size()) {
        program.executable_build = executable;
    }
    void prepare() { PrepareCheck(program, phase_units); }
    void declare() {
        DeclareProgram(program, phase_units, recovery_, lexical_binders, c_symbols);
    }
    // Constants first (dependencies first): field, parameter and result array lengths may name
    // them. Each unit's checker keeps its constant bindings for the body pass.
    void constants() {
        program.checking_phase = Program::phase_constants;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = *program.units[index];
            checkers[index] = std::make_unique<Checker>(program, unit, options_, report_);
            checkers[index]->register_functions();
            checkers[index]->constants();
        }
    }
    // D671: const items holding a layout query, once struct fields and instances resolve.
    void layout_constants() {
        program.checking_phase = Program::phase_other;
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                checkers[index]->layout_constants();
            }
        }
    }
    // Resolve all signatures before bodies, including forward-declared value types.
    void signatures() {
        program.checking_phase = Program::phase_signatures;
        BeginSignatureBounds(program);
        ResolveTemplateBounds(program, phase_units, recovery_);
        // RF2.d.7 (F-048): module aliases resolve after the template bounds above (dependencies
        // first, as constants did).
        for (size_t index : phase_units.DependencyOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            if (checkers[index]) {
                ResolveModuleAliases(program, *program.units[index]);
            }
        }
        ResolveLayoutDirectives(program, phase_units, recovery_);
        ResolveNominalSignatures(program, phase_units, recovery_);
        ResolveInterfaceSignatures(program, phase_units, recovery_, requirements_);
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            ResolveFunctionSignatures(program, *unit, recovery_, lexical_binders, checkers[index] != nullptr);
            if (checkers[index]) {
                ResolveGlobalSignatures(program, *unit, index, recovery_, c_symbols, checkers[index]->Symbols());
            }
        }
        // Conformances (including default-body method synthesis) run after every unit's
        // function and default-body template signatures are resolved.
        for (size_t index : phase_units.DeclarationOrder()) {
            const ScopedUnitVisit visiting(program, program.units[index].get());
            auto& unit = program.units[index];
            Source* operationSource = checkers[index] ? unit->source : nullptr;
            registration_.Register(*unit, operationSource);
        }
        associated_checks_.CheckBounds(program);
        c_symbols.CheckSignatures();
        {
            const Function* seen_panic_hook = nullptr;
            for (size_t index : phase_units.DeclarationOrder()) {
                auto& unit = *program.units[index];
                for (const auto& f : unit.module.functions) {
                    if (f.panic_hook) {
                        if (seen_panic_hook) {
                            unit.source->fail("E0810",
                                              "only one @runtime::panic function is allowed per "
                                              "program",
                                              f.span);
                        } else {
                            seen_panic_hook = &f;
                        }
                    }
                }
            }
        }
        // HX1.4: `import m::NAME` of a static, once every static has its type (units above run
        // in index order, not dependency order).
        for (size_t index : phase_units.DeclarationOrder()) {
            auto& unit = *program.units[index];
            const ScopedUnitVisit visiting(program, &unit);
            if (checkers[index]) {
                BindImportedStatics(program, unit, checkers[index]->Symbols());
            }
        }
        ResolvePendingSignatureBounds(program);
    }
    RequirementMatcher requirements_{program};
    AssociatedChecks associated_checks_;
    std::vector<DefaultConformanceUse> default_conformance_uses;
    ConformanceRegistration registration_{program, recovery_, requirements_, associated_checks_,
                                         default_conformance_uses};

    void layouts() {
        CheckLayouts(program, phase_units, recovery_, ActiveWorkerLayouts());
    }
    void traits() {
        CheckTraits(program, phase_units, recovery_, options_.preview_capability_promises,
                    [&](size_t index) {
                        DistinctTypeRangeChecks range_checks;
                        if (checkers[index]) {
                            auto& checker = *checkers[index];
                            range_checks.cEnumRanges = [&](const Structure& s) {
                                checker.c_enum_ranges(s);
                            };
                            range_checks.backedEnumRanges = [&](Enumeration& e) {
                                checker.backed_enum_ranges(e);
                            };
                        }
                        return range_checks;
                    });
    }
    void annotations_declare() {
        CheckAnnotationDeclarations(program, phase_units, recovery_);
    }
    // Run once under the unit and progress scopes. Parallel prefixes also
    // retain their diagnostics until commit in dependency order.
    void PrepareUnitBodies(Unit& unit, size_t index) {
        CheckBodySignatures(program, unit, recovery_);
        if (program.body_summaries) {
            program.body_summaries->EnterUnit(program, index, ParseLazyBody); // P2 b4
        }
    }
    void bodies(CheckIndex& check_scope, BodyCheckRunStats& total_stats) {
        program.checking_phase = Program::phase_bodies;
        check_scope.PrepareBodies();
        program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
        if (program.structures && program.enumerations) {
            program.nominal_contains_array->reserve(program.structures->size() +
                                                    program.enumerations->size());
        }
        associated_checks_.CheckMarkers(program);
        struct ReplaySession {
            Program& owner_;
            BodySummaries* summaries;
            std::vector<std::unique_ptr<Checker>>& checkers;
            std::optional<EffectReplay> replay;

            ReplaySession(Program& owner, std::vector<std::unique_ptr<Checker>>& ch)
                : owner_(owner), summaries(owner.body_summaries), checkers(ch) {}
            ReplaySession(const ReplaySession&) = delete;
            ReplaySession& operator=(const ReplaySession&) = delete;
            ~ReplaySession() {
                if (summaries) {
                    summaries->replay_effect = nullptr;
                }
            }

            bool Apply(const RecordedEffect& fx) {
                const size_t unit_idx = summaries->current;
                try {
                    auto action = replay->Apply(fx, unit_idx);
                    if (auto* call = std::get_if<ReplayGenericCall>(&action)) {
                        if (unit_idx < checkers.size() && checkers[unit_idx]) {
                            checkers[unit_idx]->replay_concrete_generic_call(
                                call->callee, std::move(call->args), call->use, call->callee->span);
                        }
                        return true;
                    }
                    if (auto* op = std::get_if<ReplayAsyncOperation>(&action)) {
                        if (op->owner >= checkers.size() || !checkers[op->owner]) {
                            return false;
                        }
                        auto& owner = *owner_.units[op->owner];
                        EnsureAsyncOperation(owner_, owner, *owner.source, *op->target);
                        return true;
                    }
                    return std::get<bool>(action);
                } catch (...) {
                    return false;
                }
            }
        } session(program, checkers);
        if (auto* summaries = program.body_summaries) {
            session.replay.emplace(program, summaries->replayed_instance_calls,
                                   summaries->replayed_fn_instance_calls);
            summaries->replay_effect = [&session](const RecordedEffect& fx) {
                return session.Apply(fx);
            };
        }
        const auto& order = phase_units.DependencyOrder();
        const auto* progress = report_ ? report_->m_Progress : nullptr;
        if (progress) {
            progress->Reset(order.size());
        }
        bool any_focused = false;
        for (size_t index : order) {
            if (checkers[index] && checkers[index]->focused_cursor()) {
                any_focused = true;
                break;
            }
        }
        const bool eligible = !program.navigating && !any_focused && !program.resolutions &&
                              !thread_scopes_bound();
        const auto body_policy = eligible ? ReadBodyWorkerPolicy() : BodyWorkerPolicy{false, 0};
        const bool allow_parallel = body_policy.Workers(order.size() * 8 + 16) > 1;
        std::vector<BodyTaskKey> planned_tasks;
        size_t planned_workers = 1;
        if (allow_parallel) {
            planned_tasks = PlanBodyTasks(program, order, 1, 1 << 16, true);
            planned_workers = body_policy.Workers(planned_tasks.size());
        }
        if (planned_workers <= 1) {
            for (size_t index : order) {
                const ScopedUnitVisit visiting(program, program.units[index].get());
                auto& unit = *program.units[index];
                const PassStep step(progress, unit.module.name);
                PrepareUnitBodies(unit, index);
                checkers[index]->run(executable && index == 0);
                // The next unit's summary key reads its imports' interfaces.
                checkers[index]->check_void_calls();
                CheckResultLayouts(program, unit, ActiveWorkerLayouts());
            }
        } else {
            std::vector<UnitPrefixCapture> prefix_captures(program.units.size());
            const auto batches = PlanBodyBatches(program, order);

            int32_t initial_base_symbol = 1 << 16;
            for (const auto& batch : batches) {
                if (batch.empty()) {
                    continue;
                }
                bool any_prefix_stopped = false;
                for (size_t index : batch) {
                    const ScopedUnitVisit visiting(program, program.units[index].get());
                    auto& unit = *program.units[index];
                    const PassStep step(progress, unit.module.name);
                    const size_t diag_start = unit.source->diagnostics.size();
                    const size_t warn_start = unit.source->warnings.size();
                    try {
                        PrepareUnitBodies(unit, index);
                        checkers[index]->run_serial_prefix(executable && index == 0);
                        prefix_captures[index].entered = true;
                        initial_base_symbol =
                            std::max(initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
                    } catch (const Stop&) {
                        prefix_captures[index].stopped = true;
                        any_prefix_stopped = true;
                    }
                    prefix_captures[index].Detach(*unit.source, diag_start, warn_start);
                    if (any_prefix_stopped) {
                        break;
                    }
                }

                std::vector<size_t> active_units;
                active_units.reserve(batch.size());
                for (size_t index : batch) {
                    if (prefix_captures[index].entered && !prefix_captures[index].stopped) {
                        active_units.push_back(index);
                    }
                }
                std::vector<BodyTaskKey> keys =
                    PlanBodyTasks(program, active_units, initial_base_symbol, 1 << 16, true);
                std::vector<WorkerOutcome> outcomes(keys.size());
                std::vector<BodyResult> committed_results(keys.size());

                auto slot_of = [&](const BodyTaskKey& key) -> size_t {
                    const auto it = std::lower_bound(keys.begin(), keys.end(), key);
                    return static_cast<size_t>(it - keys.begin());
                };
                auto fn_for_key = [&](const BodyTaskKey& key) -> Function& {
                    auto& u = *program.units[key.unit_index];
                    return key.is_synthesized ? *u.module.synthesized_methods[key.decl_index]
                                              : u.module.functions[key.decl_index];
                };

                auto run_wave = [&](const std::vector<BodyTaskKey>& wave_keys,
                                    BodyCheckRunStats& stats_accum) {
                    if (wave_keys.empty()) {
                        return;
                    }
                    WaveDiagnostics diagnostics(program);
                    std::vector<BodyResult> wave_results;
                    const BodyMergeStats mstats = RunParallelBodyChecks(
                        program, wave_keys, body_policy,
                        [&](BodyResult& br) {
                            const size_t slot = slot_of(br.key);
                            Function& orig = fn_for_key(br.key);
                            outcomes[slot] = Checker::run_speculative_worker(
                                *checkers[br.key.unit_index], orig, br.key.is_synthesized, br);
                        },
                        &wave_results);
                    stats_accum.unique_instances += mstats.unique_instances_committed;
                    stats_accum.deduped_instances += mstats.duplicate_instances_deduped;

                    // Detach diagnostics/warnings merged by RunParallelBodyChecks per slot so
                    // Step 3 adopts diagnostics in exact topological `order` + `decl_index`.
                    for (size_t wi = 0; wi < wave_results.size(); ++wi) {
                        const size_t slot = slot_of(wave_results[wi].key);
                        const size_t ui = wave_results[wi].key.unit_index;
                        auto& out = outcomes[slot];
                        if (!out.deferred && !out.skipped) {
                            committed_results[slot] = std::move(wave_results[wi]);
                            diagnostics.AssignSlot(ui, out, committed_results[slot].diagnostics,
                                                   committed_results[slot].warnings);
                        }
                    }
                    diagnostics.RestoreSources();
                };

                // Index planned task slots by unit_index in exact decl order before deferred rounds
                // so materialization runs in topological batch order and never unit_index order.
                std::vector<std::vector<size_t>> unit_slots(program.units.size());
                for (size_t slot = 0; slot < keys.size(); ++slot) {
                    unit_slots[keys[slot].unit_index].push_back(slot);
                }

                total_stats.tasks += keys.size();
                const size_t batch_workers = body_policy.Workers(keys.size());
                total_stats.workers = std::max(total_stats.workers, batch_workers);
                const bool run_batch_serial = batch_workers <= 1;
                if (!run_batch_serial) {
                    run_wave(keys, total_stats);

                    // Materialize unique safe DeferredInstanceRequests in topological batch + decl
                    // order across up to 4 rounds. Failed/diagnostic materializations roll back and
                    // defer to serial Step 3 so nothing leaks pre-commit or swallows Stop{}.
                    std::set<std::string> materialized_keys;
                    std::set<std::string> failed_keys;
                    InstanceMaterializer materializer(program);
                    for (size_t round = 0; round < 4; ++round) {
                        std::vector<BodyTaskKey> next_keys;
                        for (const size_t ui : batch) {
                            for (const size_t slot : unit_slots[ui]) {
                                auto& out = outcomes[slot];
                                if (!out.deferred || out.defer_non_instance || !out.miss_request) {
                                    continue;
                                }
                                const std::string req_key = out.miss_request->canonical_key;
                                if (failed_keys.contains(req_key)) {
                                    out.defer_non_instance = true;
                                    out.miss_request.reset();
                                    continue;
                                }
                                if (materialized_keys.insert(req_key).second) {
                                    const auto& req = *out.miss_request;
                                    auto& u = *program.units[ui];
                                    const ScopedUnitVisit visiting(program, &u);
                                    if (!materializer.Try(u, req)) {
                                        failed_keys.insert(req_key);
                                        out.defer_non_instance = true;
                                        out.miss_request.reset();
                                        continue;
                                    }
                                }
                                next_keys.push_back(keys[slot]);
                            }
                        }
                        if (next_keys.empty()) {
                            break;
                        }
                        std::stable_sort(next_keys.begin(), next_keys.end());
                        ++total_stats.deferred_waves;
                        run_wave(next_keys, total_stats);
                    }
                }

                for (size_t index : batch) {
                    const ScopedUnitVisit visiting(program, program.units[index].get());
                    auto& unit = *program.units[index];
                    if (program.body_summaries) {
                        program.body_summaries->current = index;
                    }
                    const size_t unit_diag_start = unit.source->diagnostics.size();
                    prefix_captures[index].Restore(*unit.source);
                    adopt_failures(*unit.source, unit_diag_start);
                    if (prefix_captures[index].stopped) {
                        throw Stop{};
                    }
                    if (!prefix_captures[index].entered) {
                        continue;
                    }
                    const bool focused = checkers[index]->focused_cursor();
                    for (const size_t slot : unit_slots[index]) {
                        Function& fn = fn_for_key(keys[slot]);
                        if (run_batch_serial) {
                            if (!fn.const_fn && !fn.closure &&
                                (!keys[slot].is_synthesized || fn.default_body_template)) {
                                (void)checkers[index]->run_single_body_serial(fn, focused);
                            }
                            continue;
                        }
                        auto& out = outcomes[slot];
                        auto& br = committed_results[slot];
                        if (out.skipped) {
                            continue;
                        }
                        if (out.deferred) {
                            ++total_stats.fallbacks;
                            (void)checkers[index]->run_single_body_serial(fn, focused);
                            continue;
                        }
                        const size_t d0 = unit.source->diagnostics.size();
                        for (auto& d : br.diagnostics) {
                            unit.source->diagnostics.push_back(std::move(d));
                        }
                        for (auto& w : br.warnings) {
                            unit.source->warnings.push_back(std::move(w));
                        }
                        adopt_failures(*unit.source, d0);
                        checkers[index]->commit_worker_outcome(fn, out, br, true);
                        if (out.stopped) {
                            throw Stop{};
                        }
                        if (const size_t limit = error_limit();
                            limit != 0 && unit.source->diagnostics.size() >= limit) {
                            if (unit.source->diagnostics.back().code != "E0002") {
                                unit.source->fail("E0002", error_limit_note(limit),
                                                  unit.source->diagnostics.back().span);
                            }
                            throw Stop{};
                        }
                    }
                    checkers[index]->run_post_bodies(focused);
                    checkers[index]->check_void_calls();
                    CheckResultLayouts(program, unit, ActiveWorkerLayouts());
                    initial_base_symbol =
                        std::max(initial_base_symbol, checkers[index]->Symbols().NextId() + 1);
                }
                if (any_prefix_stopped) {
                    throw Stop{};
                }
            } // for batch : batches
        }
        std::vector<DeferredUnitChecks> deferred_checks;
        for (size_t index : phase_units.DependencyOrder()) {
            if (!checkers[index]) {
                continue;
            }
            deferred_checks.push_back(DeferredUnitChecks{
                program.units[index].get(),
                checkers[index]->const_for_reqs(),
                checkers[index]->generic_edges(),
                checkers[index]->static_assert_reqs(),
                checkers[index]->default_self_hits(),
                checkers[index]->concrete_calls(),
            });
        }
        CheckDeferredBodyObligations(program, phase_units, default_conformance_uses,
                                     deferred_checks);
    }
};

void run_phases(Program& program, bool executable, CheckScope scope,
                BodyCheckRunStats* stats, const PassReport* report) {
    if (stats) {
        *stats = {};
    }
    const bool root_only = scope == CheckScope::kRootOnly;
    // Every unit keeps checking after an error (D201); its diagnostics reach the entry source
    // once, in report order, so the first is the one a stop-at-first checker would report (D202).
    auto& root = *program.units[0]->source;
    const size_t root_start = root.diagnostics.size();
    std::vector<std::pair<const Source*, size_t>> starts;
    starts.reserve(program.units.size());
    for (const auto& unit : program.units) {
        starts.emplace_back(unit->source, unit->source->diagnostics.size());
    }
    program.phases_complete = false;
    CheckIndex check_scope(program);
    Phases phases(program, executable, scope, ReadSemanticOptions(program.body_summaries != nullptr),
                  report);
    // Whatever stops the check, the type names it spelled count (a full check's for every
    // recheck after it, D243),
    // and later resolutions (navigation, borrows) belong to no phase (D242).
    struct Spent {
        Program& program;
        bool counting = false;
        bool root_only = false;
        ~Spent() {
            if (counting) {
                program.type_name_bytes_spent = TypeNamesSpent(program);
                if (!root_only) {
                    program.type_name_bytes_full = program.type_name_bytes_spent;
                }
            }
            program.checking_phase = Program::phase_other;
            program.root_rechecking = false;
        }
    } spent{program, false, root_only};
    try {
        // P2 a0: --timings splits resolve_and_typecheck per phase (no-op without a report).
        const auto* progress = report ? report->m_Progress : nullptr;
        auto* stages = report ? report->m_Stages : nullptr;
        const auto timed = [progress, stages](const char* name, auto&& phase) {
            // No clock, timer object or key allocation for an unobserved check.
            std::optional<StageTimer> timer;
            if (stages) {
                timer.emplace(stages, std::string("resolve_and_typecheck.") + name);
            }
            if (progress) {
                progress->Phase(name);
            }
            phase();
        };
        const PassScope stage(progress, AnalysisPass::Check, program.units.size());
        timed("prepare", [&] { phases.prepare(); });
        spent.counting = true;
        timed("declare", [&] { phases.declare(); });
        timed("constants", [&] { phases.constants(); });
        timed("signatures", [&] { phases.signatures(); });
        timed("layout_constants", [&] { phases.layout_constants(); });
        timed("layouts", [&] { phases.layouts(); });
        timed("propagate", [&] { phases.propagate(); });
        timed("traits", [&] { phases.traits(); });
        timed("annotations_declare", [&] { phases.annotations_declare(); });
        timed("bodies", [&] {
            BodyCheckRunStats local;
            phases.bodies(check_scope, stats ? *stats : local);
        });
        collect_consumed_surfaces(program);
        program.phases_complete = true;
    } catch (const Stop&) {
        merge_diagnostics(root, root_start, starts);
        spell_item_paths(program, root, root_start);
        throw;
    }
    merge_diagnostics(root, root_start, starts);
    spell_item_paths(program, root, root_start);
    if (root.diagnostics.size() > root_start) {
        throw Stop{};
    }
}
} // namespace
void check(Program& program, bool executable, BodyCheckRunStats* stats, const PassReport* report) {
    program.borrows_checked = false;
    run_phases(program, executable, CheckScope::kFull, stats, report);
}
void check_package_for_snapshot(Program& program, const PassReport* report) {
    program.borrows_checked = false;
    run_phases(program, false, CheckScope::kDependencySnapshot, nullptr, report);
}
void recheck_root(Program& program, bool executable, bool& needs_full, const PassReport* report) {
    needs_full = false;
    const auto reclaimed = [&] {
        if (program.reclaim_failed || program.snapshot_reclaim_failed) {
            return false;
        }
        return std::none_of(program.result_shapes.begin(), program.result_shapes.end(),
                            [](const auto& shape) { return shape->reclaim; });
    };
    const bool forgot = std::exchange(program.instances_forgotten, false);
    try {
        run_phases(program, executable, CheckScope::kRootOnly, nullptr, report);
    } catch (const Stop&) {
        needs_full = forgot || !reclaimed();
        throw;
    }
    needs_full = forgot || !reclaimed();
}

auto CheckDirtyBodies(Program& program, StagedBodies& edits,
                      const std::vector<std::size_t>& orderedDirty, bool executable,
                      const PassReport* report) -> BodyCheckStatus {
    const CheckIndex check_scope(program, CheckIndex::Start::kBodies);

    reset_type_interning();
    program.executable_build = executable;
    program.checking_phase = Program::phase_bodies;
    program.type_name_budget = edits.type_name_budget;
    program.alias_result_budget = edits.alias_result_budget;
    program.type_name_bytes_prior = program.type_name_bytes_full;
    program.type_name_bytes_start = interned_type_name_bytes();
    if (!program.nominal_contains_array) {
        program.nominal_contains_array = std::make_unique<StringUnorderedMap<bool>>();
        program.nominal_contains_array->reserve(program.structures->size() +
                                                program.enumerations->size());
    }
    // Ensure every unit's constant and alias indexes are initialized.
    for (const auto& uptr : program.units) {
        auto& m = uptr->module;
        if (!m.constant_index) {
            m.constant_index = std::make_unique<StringUnorderedMap<size_t>>();
            m.constant_index->reserve(m.constants.size());
            for (size_t i = 0; i < m.constants.size(); ++i) {
                if (!m.constants[i].poisoned) {
                    (*m.constant_index)[m.constants[i].name] = i;
                }
            }
        }
        if (!m.alias_index) {
            m.alias_index = std::make_unique<StringUnorderedMap<size_t>>();
            m.alias_index->reserve(m.aliases.size());
            for (size_t i = 0; i < m.aliases.size(); ++i) {
                if (!m.aliases[i].poisoned) {
                    (*m.alias_index)[m.aliases[i].name] = i;
                }
            }
        }
    }
    struct PhaseGuard {
        Program& p;
        ~PhaseGuard() {
            p.type_name_bytes_spent = TypeNamesSpent(p);
            p.checking_phase = Program::phase_other;
            p.checking_unit = nullptr;
            p.root_rechecking = false;
        }
    } const phase_guard{program};

    std::vector<std::unique_ptr<Checker>> dirty_checkers;
    dirty_checkers.reserve(orderedDirty.size());
    const auto options = ReadSemanticOptions(program.body_summaries != nullptr);
    try {
        for (const size_t u : orderedDirty) {
            auto& unit = *program.units[u];
            auto& parsed_dirty = edits.parsed[edits.parsed_pos.at(u)];
            const ScopedUnitVisit visiting(program, &unit, ensure_arena(parsed_dirty.module).get());
            auto checker = std::make_unique<Checker>(program, unit, options, report);
            checker->prepare_for_body_recheck();
            const auto& repl = parsed_dirty.replaceable_fns;
            for (const size_t fi : repl) {
                checker->check_plain_body(unit.module.functions[fi]);
            }
            dirty_checkers.push_back(std::move(checker));
        }
        for (const auto& checker : dirty_checkers) {
            checker->check_void_calls();
        }
        std::vector<std::span<const ConcreteGenericCall>> dirty_calls;
        dirty_calls.reserve(dirty_checkers.size());
        for (const auto& ch : dirty_checkers) {
            if (ch) {
                dirty_calls.push_back(ch->concrete_calls());
            }
        }
        CheckDirtyDeferredObligations(program, dirty_calls);
    } catch (const Stop&) {
        return BodyCheckStatus::Stopped;
    }
    return BodyCheckStatus::Completed;
}

namespace {
const Structure* receiver_view_struct(const Program& program, const Type& type) {
    if (!program.structures || type.form != Type::Named) {
        return nullptr;
    }
    const std::string& full = type.name.str();
    if (const auto found = program.structures->find(full); found != program.structures->end()) {
        return found->second;
    }
    if (const size_t lt = full.find('<'); lt != std::string::npos) {
        if (const auto found = program.structures->find(full.substr(0, lt));
            found != program.structures->end()) {
            return found->second;
        }
    }
    return nullptr;
}
void insert_receiver_view_entry(std::vector<ReceiverViewEntry>& entries, ReceiverViewEntry entry) {
    for (const auto& existing : entries) {
        if (existing.field_indices.size() <= entry.field_indices.size() &&
            std::equal(existing.field_indices.begin(), existing.field_indices.end(),
                       entry.field_indices.begin()) &&
            (existing.exclusive || !entry.exclusive)) {
            return;
        }
    }
    std::vector<ReceiverViewEntry> kept;
    kept.reserve(entries.size() + 1);
    bool merged = false;
    for (auto& existing : entries) {
        if (existing.field_indices == entry.field_indices) {
            existing.exclusive = existing.exclusive || entry.exclusive;
            kept.push_back(std::move(existing));
            merged = true;
            continue;
        }
        if (entry.field_indices.size() < existing.field_indices.size() &&
            std::equal(entry.field_indices.begin(), entry.field_indices.end(),
                       existing.field_indices.begin()) &&
            (entry.exclusive || !existing.exclusive)) {
            continue;
        }
        kept.push_back(std::move(existing));
    }
    if (!merged) {
        kept.push_back(std::move(entry));
    }
    entries = std::move(kept);
}
} // namespace
void resolve_receiver_view(Source& source, const Program& program, Function& f) {
    f.exported_receiver_view = {};
    if (!f.receiver_view_written) {
        return;
    }
    if (f.c_abi == Function::CAbi::Extern || !f.destructor_target.empty() || f.async_function ||
        f.closure) {
        source.fail("E0102", "this function kind cannot declare a field-scoped receiver view",
                    f.receiver_view_span);
    }
    if (!f.receiver || f.parameters.empty() || !f.parameters[0].type.reference() ||
        !f.parameters[0].type.element) {
        source.fail("E0201",
                    "a field-scoped receiver view `.{..}` requires a method with `self: &T` or "
                    "`self: &mut T`",
                    f.receiver_view_span);
    }
    const Structure* root_struct = receiver_view_struct(program, *f.parameters[0].type.element);
    if (!root_struct) {
        source.fail("E0102", "a field-scoped receiver view `.{..}` requires a struct receiver",
                    f.receiver_view_span);
    }
    if (root_struct->c_union || root_struct->c_opaque || root_struct->c_enum ||
        root_struct->ref_struct) {
        source.fail("E0102",
                    root_struct->ref_struct
                        ? "a field-scoped receiver view is not supported on a `ref struct`"
                        : "cannot scope fields on a union or opaque type",
                    f.receiver_view_span);
    }
    const bool shared_self = f.parameters[0].type.form == Type::SharedReference;
    ReceiverView resolved;
    resolved.active = true;
    for (const std::string& raw : f.receiver_view_entries) {
        const size_t colon = raw.find(':');
        const bool excl = colon != std::string::npos && raw.substr(0, colon) == "mut";
        if (shared_self && excl) {
            source.fail(
                "E0201",
                "cannot request exclusive field access in a shared '&T.{...}' receiver view",
                f.receiver_view_span);
        }
        const std::string path_str = colon != std::string::npos ? raw.substr(colon + 1) : raw;
        ReceiverViewEntry entry;
        entry.exclusive = excl;
        entry.span = f.receiver_view_span;
        const Structure* current = root_struct;
        size_t pos = 0;
        while (pos < path_str.size()) {
            const size_t dot = path_str.find('.', pos);
            const std::string seg =
                dot == std::string::npos ? path_str.substr(pos) : path_str.substr(pos, dot - pos);
            const bool last = dot == std::string::npos;
            size_t found_idx = SIZE_MAX;
            const Field* found_field = nullptr;
            for (size_t fi = 0; fi < current->fields.size(); ++fi) {
                if (current->fields[fi].name == seg) {
                    found_idx = fi;
                    found_field = &current->fields[fi];
                    break;
                }
            }
            if (!found_field) {
                source.fail("E0100", "type '" + current->name + "' has no field '" + seg + "'",
                            f.receiver_view_span);
            }
            entry.field_names.push_back(seg);
            entry.field_indices.push_back(found_idx);
            if (!last) {
                const Structure* next = receiver_view_struct(program, found_field->type);
                if (!next || next->c_union || next->c_opaque) {
                    source.fail("E0102", "cannot traverse field '" + seg + "' in a receiver view",
                                f.receiver_view_span);
                }
                current = next;
                pos = dot + 1;
            } else {
                break;
            }
        }
        insert_receiver_view_entry(resolved.entries, std::move(entry));
    }
    f.exported_receiver_view = std::move(resolved);
}
std::string format_receiver_view(const Program& program, const Function& f,
                                 const ReceiverView& view) {
    if (!view.active) {
        return {};
    }
    const Structure* root = nullptr;
    bool mut_self = false;
    if (!f.parameters.empty()) {
        mut_self = f.parameters[0].type.form == Type::MutableReference;
        if (f.parameters[0].type.element) {
            root = receiver_view_struct(program, *f.parameters[0].type.element);
        }
    }
    std::string out = ".{";
    for (size_t i = 0; i < view.entries.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        const auto& entry = view.entries[i];
        if (mut_self && !entry.exclusive) {
            out += '&';
        }
        if (!entry.field_names.empty()) {
            for (size_t k = 0; k < entry.field_names.size(); ++k) {
                if (k > 0) {
                    out += '.';
                }
                out += entry.field_names[k];
            }
            continue;
        }
        const Structure* cur = root;
        for (size_t k = 0; k < entry.field_indices.size(); ++k) {
            if (k > 0) {
                out += '.';
            }
            const size_t idx = entry.field_indices[k];
            if (!cur || idx >= cur->fields.size()) {
                out += '?';
                cur = nullptr;
            } else {
                out += cur->fields[idx].name;
                cur = receiver_view_struct(program, cur->fields[idx].type);
            }
        }
    }
    out += '}';
    return out;
}
void collect_consumed_surfaces(const Program& program) {
    surface::CollectDependencies(program, [](const Program& checked, size_t unit) {
        return checked.body_summaries && checked.body_summaries->Skips(unit);
    });
}

std::optional<SymbolReference> resolve_type_reference(Program& program, size_t unit_index,
                                                      const std::string& name) {
    if (!program.structures || !program.enumerations || unit_index >= program.units.size()) {
        return {};
    }
    auto& unit = *program.units[unit_index];
    auto& diagnostics = unit.source->diagnostics;
    const auto preserved = diagnostics.size();
    // An editor query is not a spelled use: it must not spend the program's result budget, or
    // enough hovers would push later lookups over it.
    // A navigation lookup also reaches poisoned types (D224): poison gates checking only.
    struct BudgetRestore {
        Program& program;
        size_t spent, root_spent;
        ~BudgetRestore() {
            program.alias_result_positions = spent;
            program.root_result_positions = root_spent;
            program.navigating = false;
        }
    } restore{program, program.alias_result_positions, program.root_result_positions};
    program.navigating = true;
    try {
        // A name that spells a type alias navigates to the alias, not through it to its target
        // (R3b.4). Only an alias checking resolved: this never resolves one (see above).
        if (const auto found = FindVisibleAlias(program, unit, name); found && found->alias.resolved) {
            return describe(found->owner, found->alias);
        }
        const auto type = ResolveType(program, unit, Type{name}, {0, 0});
        if (type.form != Type::Named) {
            return {};
        }
        auto owner = [&](const std::string& module_name) -> const Unit* {
            for (const auto& candidate : program.units) {
                if (candidate->module.name == module_name) {
                    return candidate.get();
                }
            }
            return nullptr;
        };
        if (auto found = program.structures->find(type.name); found != program.structures->end()) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
        if (auto found = program.enumerations->find(type.name);
            found != program.enumerations->end() && found->second->type.form == Type::Named) {
            if (const auto* defining = owner(found->second->module_name)) {
                return describe(*defining, *found->second);
            }
        }
    } catch (const Stop&) {
        diagnostics.erase(diagnostics.begin() + static_cast<std::ptrdiff_t>(preserved),
                          diagnostics.end());
    } catch (const Poisoned&) {
        // An alias that failed, or never ran, before it resolved has no target to describe
        // (D201).
        return {};
    }
    return {};
}
} // namespace crux
