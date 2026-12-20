#include "parsed_module_equivalence.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/syntax_traits.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/type.h"
#include "source/span.h"

namespace crux {

namespace {

using syntax_codec_internal::pack_traits;

struct EquivChecker {
  std::string* mismatch = nullptr;
  std::unordered_map<const Expr*, uint32_t> expr_a, expr_b;
  std::unordered_map<const Stmt*, uint32_t> stmt_a, stmt_b;
  std::unordered_map<const MatchArm*, uint32_t> arm_a, arm_b;

  bool fail(std::string_view msg) const {
    if (mismatch && mismatch->empty()) {
      *mismatch = std::string(msg);
    }
    return false;
  }

  template <typename T>
  bool eq_val(const T& x, const T& y, std::string_view label) const {
    if (x == y) {
      return true;
    }
    return fail(label);
  }

  bool eq_span(const Span& x, const Span& y, std::string_view label) const {
    return (x.start == y.start && x.end == y.end) ? true : fail(label);
  }

  bool eq_target_pred(const TargetPredicate& x,
                      const TargetPredicate& y) const {
    if (x.kind != y.kind || x.predicate != y.predicate || x.value != y.value ||
        x.span.start != y.span.start || x.span.end != y.span.end ||
        x.children.size() != y.children.size()) {
      return fail("TargetPredicate mismatch");
    }
    for (size_t i = 0; i < x.children.size(); ++i) {
      if (!eq_target_pred(x.children[i], y.children[i])) {
        return false;
      }
    }
    return true;
  }

  bool eq_target_preds(const std::vector<TargetPredicate>& x,
                       const std::vector<TargetPredicate>& y) const {
    if (x.size() != y.size()) {
      return fail("target_conditions size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      if (!eq_target_pred(x[i], y[i])) {
        return false;
      }
    }
    return true;
  }

  bool eq_builtin_anns(const std::vector<BuiltinAnnotation>& x,
                       const std::vector<BuiltinAnnotation>& y) const {
    if (x.size() != y.size()) {
      return fail("BuiltinAnnotation size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      const auto& a = x[i];
      const auto& b = y[i];
      if (a.space != b.space || a.name != b.name || a.number != b.number ||
          a.text != b.text || a.span.start != b.span.start ||
          a.span.end != b.span.end || a.more_texts != b.more_texts ||
          a.constant != b.constant ||
          a.constant_span.start != b.constant_span.start ||
          a.constant_span.end != b.constant_span.end) {
        return fail("BuiltinAnnotation mismatch");
      }
    }
    return true;
  }

  bool eq_user_anns(const std::vector<UserAnnotation>& x,
                    const std::vector<UserAnnotation>& y) {
    if (x.size() != y.size()) {
      return fail("UserAnnotation size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      const auto& a = x[i];
      const auto& b = y[i];
      if (a.path != b.path ||
          a.segment_spans.size() != b.segment_spans.size() ||
          a.path_span.start != b.path_span.start ||
          a.path_span.end != b.path_span.end || a.span.start != b.span.start ||
          a.span.end != b.span.end || a.resolved_struct != b.resolved_struct ||
          a.canonical_value != b.canonical_value ||
          a.display_value != b.display_value) {
        return fail("UserAnnotation field mismatch");
      }
      for (size_t k = 0; k < a.segment_spans.size(); ++k) {
        if (!eq_span(a.segment_spans[k], b.segment_spans[k], "segment_span")) {
          return false;
        }
      }
      if (!eq_opt_expr(a.init.get(), b.init.get()) ||
          !eq_opt_expr(a.evaluated.get(), b.evaluated.get())) {
        return false;
      }
    }
    return true;
  }

  bool eq_type_args(const TypeArguments* x, const TypeArguments* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return fail("TypeArguments null mismatch");
    }
    if (!x) {
      return true;
    }
    if (x->size() != y->size()) {
      return fail("TypeArguments size mismatch");
    }
    for (size_t i = 0; i < x->size(); ++i) {
      const auto& a = (*x)[i];
      const auto& b = (*y)[i];
      if (!eq_type(a.type, b.type) ||
          !eq_opt_expr(a.value.get(), b.value.get()) ||
          !eq_span(a.span, b.span, "TypeArgument.span") ||
          a.resolved != b.resolved) {
        return false;
      }
    }
    return true;
  }

  bool eq_type(const Type& a, const Type& b) {
    if (a.form != b.form || a.self_spelled != b.self_spelled ||
        a.parameter_scope != b.parameter_scope || a.name != b.name ||
        a.length != b.length || a.length_text != b.length_text ||
        a.spelling != b.spelling) {
      return fail("Type leaf mismatch");
    }
    if (!eq_opt_expr(a.length_expr.get(), b.length_expr.get())) {
      return false;
    }
    if ((a.element == nullptr) != (b.element == nullptr) ||
        (a.element && !eq_type(*a.element, *b.element))) {
      return fail("Type.element mismatch");
    }
    if ((a.error == nullptr) != (b.error == nullptr) ||
        (a.error && !eq_type(*a.error, *b.error))) {
      return fail("Type.error mismatch");
    }
    if ((a.traits == nullptr) != (b.traits == nullptr) ||
        (a.traits && pack_traits(*a.traits) != pack_traits(*b.traits))) {
      return fail("Type.traits mismatch");
    }
    if (!eq_type_args(a.args.get(), b.args.get())) {
      return false;
    }
    if ((a.params == nullptr) != (b.params == nullptr)) {
      return fail("Type.params null mismatch");
    }
    if (a.params) {
      if (a.params->size() != b.params->size()) {
        return fail("Type.params size mismatch");
      }
      for (size_t i = 0; i < a.params->size(); ++i) {
        if (!eq_type((*a.params)[i], (*b.params)[i])) {
          return false;
        }
      }
    }
    return true;
  }

  bool eq_opt_type(const OptionalType& a, const OptionalType& b) {
    if (a.has_value() != b.has_value()) {
      return fail("OptionalType presence mismatch");
    }
    return !a || eq_type(*a, *b);
  }

  bool eq_generic_params(const std::vector<GenericParam>& a,
                         const std::vector<GenericParam>& b) {
    if (a.size() != b.size()) {
      return fail("GenericParams size mismatch");
    }
    for (size_t i = 0; i < a.size(); ++i) {
      const auto& x = a[i];
      const auto& y = b[i];
      if (x.name != y.name || !eq_span(x.span, y.span, "GenericParam.span") ||
          x.bounds != y.bounds || !eq_opt_type(x.const_type, y.const_type) ||
          x.linear != y.linear || x.ref != y.ref ||
          !eq_opt_type(x.default_type, y.default_type) ||
          !eq_type(x.type, y.type) || x.copy_bound != y.copy_bound ||
          x.linear_bound != y.linear_bound || x.plain_bound != y.plain_bound ||
          x.share_bound != y.share_bound ||
          x.transfer_bound != y.transfer_bound ||
          x.reload_safe_bound != y.reload_safe_bound ||
          x.record_bound != y.record_bound || x.enum_bound != y.enum_bound ||
          x.no_drop_bound != y.no_drop_bound ||
          x.owned_bound != y.owned_bound ||
          x.fn_bound_mutable != y.fn_bound_mutable ||
          x.fn_bound_once != y.fn_bound_once ||
          x.fn_bound_lending != y.fn_bound_lending ||
          x.requires_result_free != y.requires_result_free ||
          x.requires_shared_borrows != y.requires_shared_borrows ||
          !eq_opt_type(x.fn_bound, y.fn_bound) ||
          !eq_opt_type(x.fn_signature, y.fn_signature) ||
          x.bound_args.size() != y.bound_args.size() ||
          x.interface_args.size() != y.interface_args.size() ||
          !eq_generic_params(x.projections, y.projections)) {
        return fail("GenericParam mismatch");
      }
      for (size_t j = 0; j < x.bound_args.size(); ++j) {
        if (!eq_type_args(x.bound_args[j].get(), y.bound_args[j].get())) {
          return false;
        }
      }
      for (size_t j = 0; j < x.interface_args.size(); ++j) {
        if (x.interface_args[j].size() != y.interface_args[j].size()) {
          return fail("interface_args size mismatch");
        }
        for (size_t k = 0; k < x.interface_args[j].size(); ++k) {
          if (!eq_type(x.interface_args[j][k], y.interface_args[j][k])) {
            return false;
          }
        }
      }
    }
    return true;
  }

  bool eq_match_pattern(const MatchPattern& x, const MatchPattern& y) {
    if (x.kind != y.kind || !eq_span(x.span, y.span, "MatchPattern.span") ||
        x.name != y.name || !eq_opt_type(x.struct_type, y.struct_type) ||
        x.entries.size() != y.entries.size() ||
        x.values.size() != y.values.size() || x.bool_val != y.bool_val ||
        x.arity != y.arity || x.rest != y.rest) {
      return fail("MatchPattern mismatch");
    }
    for (size_t i = 0; i < x.entries.size(); ++i) {
      const auto& ex = x.entries[i];
      const auto& ey = y.entries[i];
      if (ex.key != ey.key ||
          !eq_span(ex.span, ey.span, "MatchPattern.entry.span") ||
          (ex.sub == nullptr) != (ey.sub == nullptr) ||
          (ex.sub && !eq_match_pattern(*ex.sub, *ey.sub))) {
        return fail("MatchPattern.entry mismatch");
      }
    }
    for (size_t i = 0; i < x.values.size(); ++i) {
      if (!eq_opt_expr(x.values[i].low.get(), y.values[i].low.get()) ||
          !eq_opt_expr(x.values[i].high.get(), y.values[i].high.get()) ||
          !eq_span(x.values[i].span, y.values[i].span,
                   "MatchValuePattern.span") ||
          x.values[i].exclusive != y.values[i].exclusive) {
        return fail("MatchValuePattern mismatch");
      }
    }
    return true;
  }

  bool eq_match_arm(const MatchArm& x, const MatchArm& y) {
    arm_a.emplace(&x, static_cast<uint32_t>(arm_a.size()));
    arm_b.emplace(&y, static_cast<uint32_t>(arm_b.size()));
    if (!eq_span(x.span, y.span, "MatchArm.span") || x.variant != y.variant ||
        x.fields != y.fields || x.bindings != y.bindings ||
        x.field_indices != y.field_indices || x.symbols != y.symbols ||
        x.types.size() != y.types.size() ||
        x.variant_index != y.variant_index || x.wildcard != y.wildcard ||
        x.terminates != y.terminates || x.positional != y.positional ||
        x.is_struct_pattern != y.is_struct_pattern ||
        x.or_group != y.or_group ||
        x.alternatives.size() != y.alternatives.size() ||
        x.values.size() != y.values.size() ||
        (x.pattern == nullptr) != (y.pattern == nullptr) ||
        x.payload_patterns.size() != y.payload_patterns.size()) {
      return fail("MatchArm mismatch");
    }
    for (size_t i = 0; i < x.types.size(); ++i) {
      if (!eq_type(x.types[i], y.types[i])) {
        return false;
      }
    }
    for (size_t i = 0; i < x.values.size(); ++i) {
      if (!eq_opt_expr(x.values[i].low.get(), y.values[i].low.get()) ||
          !eq_opt_expr(x.values[i].high.get(), y.values[i].high.get()) ||
          !eq_span(x.values[i].span, y.values[i].span, "arm.vp.span") ||
          x.values[i].exclusive != y.values[i].exclusive) {
        return fail("MatchArm.value mismatch");
      }
    }
    if (x.pattern && !eq_match_pattern(*x.pattern, *y.pattern)) {
      return false;
    }
    for (size_t i = 0; i < x.payload_patterns.size(); ++i) {
      if ((x.payload_patterns[i] == nullptr) !=
              (y.payload_patterns[i] == nullptr) ||
          (x.payload_patterns[i] &&
           !eq_match_pattern(*x.payload_patterns[i], *y.payload_patterns[i]))) {
        return fail("MatchArm.payload_pattern mismatch");
      }
    }
    for (size_t i = 0; i < x.alternatives.size(); ++i) {
      const auto& ax = x.alternatives[i];
      const auto& ay = y.alternatives[i];
      if (!eq_span(ax.span, ay.span, "MatchArm.alt.span") ||
          ax.variant != ay.variant || ax.fields != ay.fields ||
          ax.bindings != ay.bindings || ax.positional != ay.positional ||
          ax.payload_patterns.size() != ay.payload_patterns.size()) {
        return fail("MatchArm.alternative mismatch");
      }
      for (size_t j = 0; j < ax.payload_patterns.size(); ++j) {
        if ((ax.payload_patterns[j] == nullptr) !=
                (ay.payload_patterns[j] == nullptr) ||
            (ax.payload_patterns[j] &&
             !eq_match_pattern(*ax.payload_patterns[j],
                               *ay.payload_patterns[j]))) {
          return fail("MatchArm.alt.payload_pattern mismatch");
        }
      }
    }
    return eq_opt_expr(x.guard.get(), y.guard.get()) &&
           eq_opt_expr(x.expr.get(), y.expr.get()) &&
           eq_opt_stmt(x.body.get(), y.body.get()) &&
           eq_target_preds(x.target_conditions, y.target_conditions);
  }

  bool eq_opt_expr(const Expr* x, const Expr* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return fail("Expr null mismatch");
    }
    if (!x) {
      return true;
    }
    expr_a.emplace(x, static_cast<uint32_t>(expr_a.size()));
    expr_b.emplace(y, static_cast<uint32_t>(expr_b.size()));
    if (x->kind != y->kind || x->literal != y->literal ||
        !eq_span(x->span, y->span, "Expr.span") || x->text != y->text ||
        x->symbol != y->symbol || x->dyn_slot != y->dyn_slot ||
        x->wrap != y->wrap || x->parenthesized != y->parenthesized ||
        x->raw_value_read != y->raw_value_read ||
        x->range_index != y->range_index ||
        x->rest_defaults != y->rest_defaults ||
        x->type_args_on_type != y->type_args_on_type ||
        x->self_spelled != y->self_spelled ||
        x->params_pack != y->params_pack ||
        x->borrow_carried != y->borrow_carried || x->is_place != y->is_place ||
        x->mutable_place != y->mutable_place ||
        x->redundant_cast != y->redundant_cast ||
        x->union_member != y->union_member || x->terminates != y->terminates ||
        x->statement_match != y->statement_match ||
        x->operands_first != y->operands_first ||
        x->fresh_loan != y->fresh_loan || x->carried_view != y->carried_view ||
        x->store_result != y->store_result ||
        x->moves_opaque_inputs != y->moves_opaque_inputs ||
        x->autoref != y->autoref || x->scoped_spawn != y->scoped_spawn ||
        x->interpolation != y->interpolation ||
        x->prechecked != y->prechecked ||
        x->result_constructor != y->result_constructor ||
        x->layout_query != y->layout_query ||
        x->embed_pending != y->embed_pending ||
        x->tree_depth != y->tree_depth ||
        x->module_segments != y->module_segments ||
        x->link_name != y->link_name || x->packed_align != y->packed_align ||
        x->bit_width != y->bit_width || x->borrow_source != y->borrow_source ||
        x->borrow_field != y->borrow_field ||
        x->field_names != y->field_names ||
        x->field_indices != y->field_indices ||
        x->args.size() != y->args.size() || x->arms.size() != y->arms.size()) {
      return fail("Expr field mismatch");
    }
    if (static_cast<bool>(x->constant) != static_cast<bool>(y->constant) ||
        (x->constant && *x->constant != *y->constant)) {
      return fail("Expr.constant mismatch");
    }
    if (x->floating_constant.has_value() != y->floating_constant.has_value()) {
      return fail("Expr.floating_constant presence mismatch");
    }
    if (x->floating_constant) {
      uint64_t ba = 0;
      uint64_t bb = 0;
      std::memcpy(&ba, &*x->floating_constant, sizeof(ba));
      std::memcpy(&bb, &*y->floating_constant, sizeof(bb));
      if (ba != bb) {
        return fail("Expr.floating_constant bits mismatch");
      }
    }
    if (!eq_type(x->type, y->type) ||
        x->cast_type.present() != y->cast_type.present() ||
        (x->cast_type.present() &&
         !eq_type(x->cast_type.get(), y->cast_type.get())) ||
        !eq_type_args(x->type_args.get(), y->type_args.get()) ||
        !eq_opt_expr(x->count.get(), y->count.get())) {
      return false;
    }
    for (size_t i = 0; i < x->args.size(); ++i) {
      if (!eq_opt_expr(x->args[i].get(), y->args[i].get())) {
        return false;
      }
    }
    for (size_t i = 0; i < x->arms.size(); ++i) {
      if ((x->arms[i] == nullptr) != (y->arms[i] == nullptr) ||
          (x->arms[i] && !eq_match_arm(*x->arms[i], *y->arms[i]))) {
        return false;
      }
    }
    return true;
  }

  bool eq_opt_stmt(const Stmt* x, const Stmt* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return fail("Stmt null mismatch");
    }
    if (!x) {
      return true;
    }
    stmt_a.emplace(x, static_cast<uint32_t>(stmt_a.size()));
    stmt_b.emplace(y, static_cast<uint32_t>(stmt_b.size()));
    if (x->kind != y->kind || x->mutable_binding != y->mutable_binding ||
        x->value_first != y->value_first ||
        x->unsafe_block != y->unsafe_block ||
        x->if_let_pattern != y->if_let_pattern ||
        x->range_for != y->range_for || x->for_in != y->for_in ||
        x->for_exclusive != y->for_exclusive ||
        x->for_enumerate != y->for_enumerate ||
        x->destructure_part != y->destructure_part ||
        x->destructure_end != y->destructure_end ||
        x->consume_self != y->consume_self || x->async_let != y->async_let ||
        x->symbol != y->symbol || x->loop_depth != y->loop_depth ||
        !eq_span(x->span, y->span, "Stmt.span") || x->name != y->name ||
        x->op != y->op || x->label != y->label ||
        (x->destructure == nullptr) != (y->destructure == nullptr) ||
        (x->const_for == nullptr) != (y->const_for == nullptr) ||
        !eq_opt_type(x->annotation, y->annotation) ||
        !eq_type(x->type, y->type) ||
        x->statements.size() != y->statements.size()) {
      return fail("Stmt field mismatch");
    }
    if (x->destructure) {
      const auto& dx = *x->destructure;
      const auto& dy = *y->destructure;
      if (!eq_type(dx.type, dy.type) || dx.fields != dy.fields ||
          dx.names != dy.names || dx.spans.size() != dy.spans.size() ||
          dx.indices != dy.indices || dx.arity != dy.arity ||
          dx.rest != dy.rest || dx.tuple != dy.tuple ||
          dx.allow_ref != dy.allow_ref) {
        return fail("Stmt.destructure mismatch");
      }
      for (size_t i = 0; i < dx.spans.size(); ++i) {
        if (!eq_span(dx.spans[i], dy.spans[i], "Stmt.destructure.span")) {
          return false;
        }
      }
    }
    if (x->const_for) {
      const auto& cx = *x->const_for;
      const auto& cy = *y->const_for;
      if (cx.kind != cy.kind || cx.var_name != cy.var_name ||
          !eq_span(cx.var_span, cy.var_span, "const_for.var_span") ||
          cx.param_name != cy.param_name ||
          !eq_generic_params(cx.bounds, cy.bounds) ||
          cx.prefix_types.size() != cy.prefix_types.size() ||
          !eq_type(cx.target_type, cy.target_type) ||
          !eq_type(cx.field_type, cy.field_type) ||
          cx.parent_variant_symbol != cy.parent_variant_symbol) {
        return fail("Stmt.const_for mismatch");
      }
      for (size_t i = 0; i < cx.prefix_types.size(); ++i) {
        if (!eq_type(cx.prefix_types[i], cy.prefix_types[i])) {
          return false;
        }
      }
    }
    if (!eq_opt_expr(x->expr.get(), y->expr.get()) ||
        !eq_opt_expr(x->condition.get(), y->condition.get()) ||
        !eq_opt_expr(x->place.get(), y->place.get())) {
      return false;
    }
    for (size_t i = 0; i < x->statements.size(); ++i) {
      if (!eq_opt_stmt(x->statements[i].get(), y->statements[i].get())) {
        return false;
      }
    }
    return eq_opt_stmt(x->body.get(), y->body.get()) &&
           eq_opt_stmt(x->otherwise.get(), y->otherwise.get()) &&
           eq_opt_stmt(x->init.get(), y->init.get()) &&
           eq_opt_stmt(x->increment.get(), y->increment.get());
  }

  bool eq_function(const Function& a, const Function& b) {
    if (a.name != b.name || a.link_name != b.link_name ||
        !eq_builtin_anns(a.annotations, b.annotations) ||
        !eq_user_anns(a.user_annotations, b.user_annotations) ||
        a.inline_hint != b.inline_hint ||
        a.destructor_target != b.destructor_target ||
        a.borrow_from != b.borrow_from ||
        a.borrow_from_fields != b.borrow_from_fields ||
        a.borrow_field != b.borrow_field || a.abi != b.abi ||
        a.dyn_slot != b.dyn_slot || a.borrow_source != b.borrow_source ||
        a.borrow_from_more != b.borrow_from_more ||
        !eq_span(a.receiver_view_span, b.receiver_view_span, "fn.rv_span") ||
        a.receiver_view_entries != b.receiver_view_entries ||
        !eq_span(a.span, b.span, "fn.span") ||
        a.public_symbol != b.public_symbol || a.receiver != b.receiver ||
        a.unsafe_function != b.unsafe_function || a.const_fn != b.const_fn ||
        a.package_only != b.package_only || a.never_result != b.never_result ||
        a.async_function != b.async_function || a.c_abi != b.c_abi ||
        a.c_variadic != b.c_variadic || a.builtin != b.builtin ||
        a.has_default_body != b.has_default_body ||
        a.expression_body != b.expression_body ||
        a.infer_closure_result != b.infer_closure_result ||
        a.closure != b.closure || a.closure_outer != b.closure_outer ||
        a.closure_moves != b.closure_moves || a.test != b.test ||
        a.test_serial != b.test_serial || a.bench != b.bench ||
        a.panic_hook != b.panic_hook || a.test_name != b.test_name ||
        a.test_panics != b.test_panics || a.test_tags != b.test_tags ||
        !eq_span(a.lazy_body, b.lazy_body, "fn.lazy_body") ||
        !eq_span(a.doc, b.doc, "fn.doc") ||
        !eq_generic_params(a.generics, b.generics) ||
        !eq_generic_params(a.owner_bounds, b.owner_bounds) ||
        !eq_span(a.owner_bounds_span, b.owner_bounds_span, "fn.ob_span") ||
        a.owner_generics != b.owner_generics ||
        !eq_opt_type(a.method_type, b.method_type) ||
        !eq_opt_type(a.receiver_path, b.receiver_path) ||
        !eq_opt_type(a.conformance_qualifier, b.conformance_qualifier) ||
        !eq_type(a.result, b.result) ||
        a.parameters.size() != b.parameters.size() ||
        a.replaces_parameters != b.replaces_parameters ||
        !eq_target_preds(a.target_conditions, b.target_conditions)) {
      return fail("Function field mismatch");
    }
    for (size_t i = 0; i < a.parameters.size(); ++i) {
      const auto& px = a.parameters[i];
      const auto& py = b.parameters[i];
      if (px.name != py.name || !eq_type(px.type, py.type) ||
          !eq_span(px.span, py.span, "Param.span") ||
          px.mutable_binding != py.mutable_binding || px.symbol != py.symbol ||
          px.raw_address != py.raw_address || px.params != py.params ||
          px.pinning != py.pinning) {
        return fail("Parameter mismatch");
      }
    }
    return eq_opt_stmt(a.body.get(), b.body.get());
  }

  bool eq_field(const Field& a, const Field& b) {
    return a.name == b.name && eq_type(a.type, b.type) &&
           eq_span(a.span, b.span, "Field.span") &&
           a.public_symbol == b.public_symbol &&
           a.package_only == b.package_only &&
           eq_span(a.doc, b.doc, "Field.doc") &&
           eq_builtin_anns(a.annotations, b.annotations) &&
           eq_user_anns(a.user_annotations, b.user_annotations) &&
           a.has_default == b.has_default;
  }

  bool eq_module(const Module& a, const Module& b) {
    if (a.name != b.name ||
        !eq_span(a.declared_std_root, b.declared_std_root, "std_root") ||
        !eq_span(a.doc, b.doc, "Module.doc") || a.inactive != b.inactive ||
        a.functions.size() != b.functions.size() ||
        a.constants.size() != b.constants.size() ||
        a.aliases.size() != b.aliases.size() ||
        a.imports.size() != b.imports.size() ||
        a.structures.size() != b.structures.size() ||
        a.enumerations.size() != b.enumerations.size() ||
        a.globals.size() != b.globals.size() ||
        a.interfaces.size() != b.interfaces.size() ||
        a.std_only.size() != b.std_only.size() ||
        a.pkg_only.size() != b.pkg_only.size() ||
        a.conformances.size() != b.conformances.size() ||
        a.associated_definitions.size() != b.associated_definitions.size() ||
        a.explicit_owner_args.size() != b.explicit_owner_args.size() ||
        a.static_asserts.size() != b.static_asserts.size() ||
        a.condition_inputs != b.condition_inputs ||
        !eq_target_preds(a.target_conditions, b.target_conditions) ||
        a.embeds.size() != b.embeds.size() ||
        a.condition_blocks.size() != b.condition_blocks.size()) {
      return fail("Module top-level field or count mismatch");
    }
    for (size_t i = 0; i < a.functions.size(); ++i) {
      if (!eq_function(a.functions[i], b.functions[i])) {
        return false;
      }
    }
    for (size_t i = 0; i < a.constants.size(); ++i) {
      const auto& x = a.constants[i];
      const auto& y = b.constants[i];
      if (x.name != y.name || x.link_name != y.link_name ||
          !eq_type(x.type, y.type) ||
          !eq_opt_expr(x.expr.get(), y.expr.get()) ||
          !eq_span(x.span, y.span, "Constant.span") ||
          x.public_symbol != y.public_symbol || x.symbol != y.symbol ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          x.poisoned != y.poisoned || x.placeholder != y.placeholder ||
          x.late != y.late || !eq_span(x.doc, y.doc, "Constant.doc")) {
        return fail("Constant mismatch");
      }
    }
    for (size_t i = 0; i < a.aliases.size(); ++i) {
      const auto& x = a.aliases[i];
      const auto& y = b.aliases[i];
      if (x.name != y.name || !eq_type(x.target, y.target) ||
          !eq_span(x.span, y.span, "TypeAlias.span") ||
          x.public_symbol != y.public_symbol ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          !eq_generic_params(x.generics, y.generics) ||
          !eq_opt_type(x.resolved, y.resolved) ||
          !eq_span(x.doc, y.doc, "TypeAlias.doc")) {
        return fail("TypeAlias mismatch");
      }
    }
    for (size_t i = 0; i < a.imports.size(); ++i) {
      const auto& x = a.imports[i];
      const auto& y = b.imports[i];
      if (x.path != y.path || x.alias != y.alias ||
          !eq_span(x.span, y.span, "Import.span") ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          x.public_symbol != y.public_symbol || x.c_header != y.c_header) {
        return fail("Import mismatch");
      }
    }
    for (size_t i = 0; i < a.structures.size(); ++i) {
      const auto& x = a.structures[i];
      const auto& y = b.structures[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !eq_span(x.span, y.span, "Structure.span") ||
          !eq_span(x.doc, y.doc, "Structure.doc") || !eq_type(x.type, y.type) ||
          x.fields.size() != y.fields.size() ||
          !eq_generic_params(x.generics, y.generics) ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          !eq_builtin_anns(x.annotations, y.annotations) ||
          !eq_user_anns(x.user_annotations, y.user_annotations) ||
          x.public_symbol != y.public_symbol || x.c_layout != y.c_layout ||
          x.reflect != y.reflect || x.c_union != y.c_union ||
          x.ref_struct != y.ref_struct || x.tuple != y.tuple ||
          x.linear != y.linear || x.distinct != y.distinct ||
          x.c_enum != y.c_enum || x.c_opaque != y.c_opaque ||
          x.unsafe_share != y.unsafe_share ||
          x.unsafe_transfer != y.unsafe_transfer ||
          x.unsafe_reload_safe != y.unsafe_reload_safe ||
          x.c_enum_members.size() != y.c_enum_members.size()) {
        return fail("Structure mismatch");
      }
      for (size_t j = 0; j < x.fields.size(); ++j) {
        if (!eq_field(x.fields[j], y.fields[j])) {
          return false;
        }
      }
      for (size_t j = 0; j < x.c_enum_members.size(); ++j) {
        if (x.c_enum_members[j].name != y.c_enum_members[j].name ||
            x.c_enum_members[j].value != y.c_enum_members[j].value ||
            !eq_span(x.c_enum_members[j].span, y.c_enum_members[j].span,
                     "ce.span")) {
          return fail("CEnumMember mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.enumerations.size(); ++i) {
      const auto& x = a.enumerations[i];
      const auto& y = b.enumerations[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !eq_type(x.type, y.type) || !eq_span(x.span, y.span, "Enum.span") ||
          x.public_symbol != y.public_symbol ||
          !eq_opt_type(x.repr_type, y.repr_type) ||
          x.variants.size() != y.variants.size() ||
          !eq_builtin_anns(x.annotations, y.annotations) ||
          !eq_user_anns(x.user_annotations, y.user_annotations) ||
          !eq_generic_params(x.generics, y.generics) ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          x.ref_enum != y.ref_enum || x.linear != y.linear ||
          x.unsafe_share != y.unsafe_share ||
          x.unsafe_transfer != y.unsafe_transfer ||
          x.unsafe_reload_safe != y.unsafe_reload_safe ||
          !eq_span(x.doc, y.doc, "Enum.doc")) {
        return fail("Enumeration mismatch");
      }
      for (size_t j = 0; j < x.variants.size(); ++j) {
        const auto& vx = x.variants[j];
        const auto& vy = y.variants[j];
        if (vx.name != vy.name || !eq_span(vx.span, vy.span, "Variant.span") ||
            vx.fields.size() != vy.fields.size() ||
            !eq_span(vx.doc, vy.doc, "v.doc") || vx.wraps != vy.wraps ||
            !eq_target_preds(vx.target_conditions, vy.target_conditions) ||
            vx.inactive != vy.inactive ||
            !eq_user_anns(vx.user_annotations, vy.user_annotations) ||
            !eq_opt_expr(vx.discriminant.get(), vy.discriminant.get()) ||
            vx.has_discriminant != vy.has_discriminant ||
            vx.discriminant_value != vy.discriminant_value) {
          return fail("Variant mismatch");
        }
        for (size_t k = 0; k < vx.fields.size(); ++k) {
          if (!eq_field(vx.fields[k], vy.fields[k])) {
            return false;
          }
        }
      }
    }
    for (size_t i = 0; i < a.globals.size(); ++i) {
      const auto& x = a.globals[i];
      const auto& y = b.globals[i];
      if (x.name != y.name || !eq_span(x.span, y.span, "Global.span") ||
          !eq_opt_type(x.annotation, y.annotation) ||
          !eq_opt_expr(x.initializer.get(), y.initializer.get()) ||
          !eq_type(x.type, y.type) || x.link_name != y.link_name ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          !eq_builtin_anns(x.annotations, y.annotations) ||
          !eq_user_anns(x.user_annotations, y.user_annotations) ||
          x.mutable_binding != y.mutable_binding ||
          x.public_symbol != y.public_symbol || x.c_extern != y.c_extern ||
          x.dllimport != y.dllimport || x.is_static != y.is_static ||
          x.per_thread != y.per_thread ||
          !eq_span(x.doc, y.doc, "Global.doc")) {
        return fail("Global mismatch");
      }
    }
    for (size_t i = 0; i < a.interfaces.size(); ++i) {
      const auto& x = a.interfaces[i];
      const auto& y = b.interfaces[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !eq_span(x.span, y.span, "Interface.span") ||
          x.public_symbol != y.public_symbol ||
          !eq_generic_params(x.generics, y.generics) ||
          x.requirements.size() != y.requirements.size() ||
          x.types.size() != y.types.size() ||
          x.constants.size() != y.constants.size() ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          x.unsafe_interface != y.unsafe_interface ||
          !eq_span(x.doc, y.doc, "Interface.doc") ||
          !eq_builtin_anns(x.annotations, y.annotations)) {
        return fail("Interface mismatch");
      }
      for (size_t j = 0; j < x.requirements.size(); ++j) {
        if (!eq_function(x.requirements[j], y.requirements[j])) {
          return false;
        }
      }
      for (size_t j = 0; j < x.types.size(); ++j) {
        const auto& tx = x.types[j];
        const auto& ty = y.types[j];
        if (tx.name != ty.name || !eq_opt_type(tx.type, ty.type) ||
            !eq_span(tx.span, ty.span, "at.span") || tx.ref != ty.ref ||
            tx.head != ty.head || !eq_generic_params(tx.bound, ty.bound)) {
          return fail("AssociatedType mismatch");
        }
      }
      for (size_t j = 0; j < x.constants.size(); ++j) {
        const auto& cx = x.constants[j];
        const auto& cy = y.constants[j];
        if (cx.name != cy.name || !eq_type(cx.type, cy.type) ||
            !eq_span(cx.span, cy.span, "ac.span") || cx.head != cy.head) {
          return fail("AssociatedConst mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.conformances.size(); ++i) {
      const auto& x = a.conformances[i];
      const auto& y = b.conformances[i];
      if (!eq_type(x.interface_type, y.interface_type) ||
          !eq_type(x.target, y.target) || !eq_span(x.span, y.span, "cd.span") ||
          !eq_span(x.statement_span, y.statement_span, "cd.statement_span") ||
          x.unsafe_marker != y.unsafe_marker || x.negated != y.negated ||
          x.statement != y.statement ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          !eq_generic_params(x.statement_generics, y.statement_generics) ||
          x.owner != y.owner || x.owner_enumeration != y.owner_enumeration) {
        return fail("ConformanceDecl mismatch");
      }
    }
    for (size_t i = 0; i < a.associated_definitions.size(); ++i) {
      const auto& x = a.associated_definitions[i];
      const auto& y = b.associated_definitions[i];
      if (!eq_type(x.owner, y.owner) ||
          !eq_opt_type(x.interface, y.interface) || x.name != y.name ||
          !eq_type(x.type, y.type) || !eq_span(x.span, y.span, "ad.span") ||
          !eq_target_preds(x.target_conditions, y.target_conditions) ||
          x.statement != y.statement) {
        return fail("AssociatedDefinition mismatch");
      }
    }
    for (size_t i = 0; i < a.static_asserts.size(); ++i) {
      const auto& x = a.static_asserts[i];
      const auto& y = b.static_asserts[i];
      if (!eq_opt_expr(x.expr.get(), y.expr.get()) ||
          !eq_span(x.span, y.span, "sa.span") ||
          !eq_target_preds(x.target_conditions, y.target_conditions)) {
        return fail("StaticAssertion mismatch");
      }
    }
    // Verify internal pointer links resolve to identical traversal IDs.
    for (size_t i = 0; i < a.embeds.size(); ++i) {
      if (a.embeds[i].start != b.embeds[i].start ||
          (a.embeds[i].node == nullptr) != (b.embeds[i].node == nullptr)) {
        return fail("EmbedSite mismatch");
      }
      if (a.embeds[i].node) {
        const auto ia = expr_a.find(a.embeds[i].node);
        const auto ib = expr_b.find(b.embeds[i].node);
        if (ia == expr_a.end() || ib == expr_b.end() ||
            ia->second != ib->second) {
          return fail("EmbedSite node ID mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.condition_blocks.size(); ++i) {
      const auto& ca = a.condition_blocks[i];
      const auto& cb = b.condition_blocks[i];
      if (ca.start != cb.start ||
          !eq_target_preds(ca.conditions, cb.conditions) ||
          (ca.block == nullptr) != (cb.block == nullptr) ||
          (ca.match == nullptr) != (cb.match == nullptr) ||
          (ca.arm == nullptr) != (cb.arm == nullptr)) {
        return fail("ConditionBlock mismatch");
      }
      if (ca.block) {
        const auto ia = stmt_a.find(ca.block);
        const auto ib = stmt_b.find(cb.block);
        if (ia == stmt_a.end() || ib == stmt_b.end() ||
            ia->second != ib->second) {
          return fail("ConditionBlock.block ID mismatch");
        }
      }
      if (ca.match) {
        const auto ia = expr_a.find(ca.match);
        const auto ib = expr_b.find(cb.match);
        if (ia == expr_a.end() || ib == expr_b.end() ||
            ia->second != ib->second) {
          return fail("ConditionBlock.match ID mismatch");
        }
      }
      if (ca.arm) {
        const auto ia = arm_a.find(ca.arm);
        const auto ib = arm_b.find(cb.arm);
        if (ia == arm_a.end() || ib == arm_b.end() ||
            ia->second != ib->second) {
          return fail("ConditionBlock.arm ID mismatch");
        }
      }
    }
    return true;
  }
};

}  // namespace

bool parsed_modules_equivalent(const Module& a, const Module& b,
                               std::string* mismatch) {
  EquivChecker checker{mismatch, {}, {}, {}, {}, {}, {}};
  return checker.eq_module(a, b);
}

}  // namespace crux
