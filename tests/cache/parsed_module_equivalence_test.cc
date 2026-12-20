#include "parsed_module_equivalence.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "cache/snapshot/syntax_traits.h"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"

namespace Agni {

namespace {

using syntax_codec_internal::PackTraits;

struct EquivChecker {
  std::string* mismatch = nullptr;
  std::unordered_map<const Expr*, uint32_t> expr_a, expr_b;
  std::unordered_map<const Stmt*, uint32_t> stmt_a, stmt_b;
  std::unordered_map<const MatchArm*, uint32_t> arm_a, arm_b;

  bool Fail(std::string_view msg) const {
    if (mismatch && mismatch->empty()) {
      *mismatch = std::string(msg);
    }
    return false;
  }

  template <typename T>
  bool EqVal(const T& x, const T& y, std::string_view label) const {
    if (x == y) {
      return true;
    }
    return Fail(label);
  }

  bool EqSpan(const Span& x, const Span& y, std::string_view label) const {
    return (x.m_Start == y.m_Start && x.m_End == y.m_End) ? true : Fail(label);
  }

  bool EqTargetPred(const TargetPredicate& x, const TargetPredicate& y) const {
    if (x.kind != y.kind || x.predicate != y.predicate || x.value != y.value ||
        x.span.m_Start != y.span.m_Start || x.span.m_End != y.span.m_End ||
        x.children.size() != y.children.size()) {
      return Fail("TargetPredicate mismatch");
    }
    for (size_t i = 0; i < x.children.size(); ++i) {
      if (!EqTargetPred(x.children[i], y.children[i])) {
        return false;
      }
    }
    return true;
  }

  bool EqTargetPreds(const std::vector<TargetPredicate>& x,
                     const std::vector<TargetPredicate>& y) const {
    if (x.size() != y.size()) {
      return Fail("target_conditions size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      if (!EqTargetPred(x[i], y[i])) {
        return false;
      }
    }
    return true;
  }

  bool EqBuiltinAnns(const std::vector<BuiltinAnnotation>& x,
                     const std::vector<BuiltinAnnotation>& y) const {
    if (x.size() != y.size()) {
      return Fail("BuiltinAnnotation size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      const auto& a = x[i];
      const auto& b = y[i];
      if (a.space != b.space || a.name != b.name || a.number != b.number ||
          a.text != b.text || a.span.m_Start != b.span.m_Start ||
          a.span.m_End != b.span.m_End || a.more_texts != b.more_texts ||
          a.constant != b.constant ||
          a.constant_span.m_Start != b.constant_span.m_Start ||
          a.constant_span.m_End != b.constant_span.m_End) {
        return Fail("BuiltinAnnotation mismatch");
      }
    }
    return true;
  }

  bool EqUserAnns(const std::vector<UserAnnotation>& x,
                  const std::vector<UserAnnotation>& y) {
    if (x.size() != y.size()) {
      return Fail("UserAnnotation size mismatch");
    }
    for (size_t i = 0; i < x.size(); ++i) {
      const auto& a = x[i];
      const auto& b = y[i];
      if (a.path != b.path ||
          a.segment_spans.size() != b.segment_spans.size() ||
          a.path_span.m_Start != b.path_span.m_Start ||
          a.path_span.m_End != b.path_span.m_End || a.span.m_Start != b.span.m_Start ||
          a.span.m_End != b.span.m_End || a.resolved_struct != b.resolved_struct ||
          a.canonical_value != b.canonical_value ||
          a.display_value != b.display_value) {
        return Fail("UserAnnotation field mismatch");
      }
      for (size_t k = 0; k < a.segment_spans.size(); ++k) {
        if (!EqSpan(a.segment_spans[k], b.segment_spans[k], "segment_span")) {
          return false;
        }
      }
      if (!EqOptExpr(a.init.get(), b.init.get()) ||
          !EqOptExpr(a.evaluated.get(), b.evaluated.get())) {
        return false;
      }
    }
    return true;
  }

  bool EqTypeArgs(const TypeArguments* x, const TypeArguments* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return Fail("TypeArguments null mismatch");
    }
    if (!x) {
      return true;
    }
    if (x->size() != y->size()) {
      return Fail("TypeArguments size mismatch");
    }
    for (size_t i = 0; i < x->size(); ++i) {
      const auto& a = (*x)[i];
      const auto& b = (*y)[i];
      if (!EqType(a.type, b.type) || !EqOptExpr(a.value.get(), b.value.get()) ||
          !EqSpan(a.span, b.span, "TypeArgument.span") ||
          a.resolved != b.resolved) {
        return false;
      }
    }
    return true;
  }

  bool EqType(const Type& a, const Type& b) {
    if (a.form != b.form || a.self_spelled != b.self_spelled ||
        a.parameter_scope != b.parameter_scope || a.name != b.name ||
        a.length != b.length || a.length_text != b.length_text ||
        a.spelling != b.spelling) {
      return Fail("Type leaf mismatch");
    }
    if (!EqOptExpr(a.length_expr.get(), b.length_expr.get())) {
      return false;
    }
    if ((a.element == nullptr) != (b.element == nullptr) ||
        (a.element && !EqType(*a.element, *b.element))) {
      return Fail("Type.element mismatch");
    }
    if ((a.error == nullptr) != (b.error == nullptr) ||
        (a.error && !EqType(*a.error, *b.error))) {
      return Fail("Type.error mismatch");
    }
    if ((a.traits == nullptr) != (b.traits == nullptr) ||
        (a.traits && PackTraits(*a.traits) != PackTraits(*b.traits))) {
      return Fail("Type.traits mismatch");
    }
    if (!EqTypeArgs(a.args.get(), b.args.get())) {
      return false;
    }
    if ((a.params == nullptr) != (b.params == nullptr)) {
      return Fail("Type.params null mismatch");
    }
    if (a.params) {
      if (a.params->size() != b.params->size()) {
        return Fail("Type.params size mismatch");
      }
      for (size_t i = 0; i < a.params->size(); ++i) {
        if (!EqType((*a.params)[i], (*b.params)[i])) {
          return false;
        }
      }
    }
    return true;
  }

  bool EqOptType(const OptionalType& a, const OptionalType& b) {
    if (a.has_value() != b.has_value()) {
      return Fail("OptionalType presence mismatch");
    }
    return !a || EqType(*a, *b);
  }

  bool EqGenericParams(const std::vector<GenericParam>& a,
                       const std::vector<GenericParam>& b) {
    if (a.size() != b.size()) {
      return Fail("GenericParams size mismatch");
    }
    for (size_t i = 0; i < a.size(); ++i) {
      const auto& x = a[i];
      const auto& y = b[i];
      if (x.name != y.name || !EqSpan(x.span, y.span, "GenericParam.span") ||
          x.bounds != y.bounds || !EqOptType(x.const_type, y.const_type) ||
          x.linear != y.linear || x.ref != y.ref ||
          !EqOptType(x.default_type, y.default_type) ||
          !EqType(x.type, y.type) || x.copy_bound != y.copy_bound ||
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
          !EqOptType(x.fn_bound, y.fn_bound) ||
          !EqOptType(x.fn_signature, y.fn_signature) ||
          x.bound_args.size() != y.bound_args.size() ||
          x.interface_args.size() != y.interface_args.size() ||
          !EqGenericParams(x.projections, y.projections)) {
        return Fail("GenericParam mismatch");
      }
      for (size_t j = 0; j < x.bound_args.size(); ++j) {
        if (!EqTypeArgs(x.bound_args[j].get(), y.bound_args[j].get())) {
          return false;
        }
      }
      for (size_t j = 0; j < x.interface_args.size(); ++j) {
        if (x.interface_args[j].size() != y.interface_args[j].size()) {
          return Fail("interface_args size mismatch");
        }
        for (size_t k = 0; k < x.interface_args[j].size(); ++k) {
          if (!EqType(x.interface_args[j][k], y.interface_args[j][k])) {
            return false;
          }
        }
      }
    }
    return true;
  }

  bool EqMatchPattern(const MatchPattern& x, const MatchPattern& y) {
    if (x.kind != y.kind || !EqSpan(x.span, y.span, "MatchPattern.span") ||
        x.name != y.name || !EqOptType(x.struct_type, y.struct_type) ||
        x.entries.size() != y.entries.size() ||
        x.values.size() != y.values.size() || x.bool_val != y.bool_val ||
        x.arity != y.arity || x.rest != y.rest) {
      return Fail("MatchPattern mismatch");
    }
    for (size_t i = 0; i < x.entries.size(); ++i) {
      const auto& ex = x.entries[i];
      const auto& ey = y.entries[i];
      if (ex.key != ey.key ||
          !EqSpan(ex.span, ey.span, "MatchPattern.entry.span") ||
          (ex.sub == nullptr) != (ey.sub == nullptr) ||
          (ex.sub && !EqMatchPattern(*ex.sub, *ey.sub))) {
        return Fail("MatchPattern.entry mismatch");
      }
    }
    for (size_t i = 0; i < x.values.size(); ++i) {
      if (!EqOptExpr(x.values[i].low.get(), y.values[i].low.get()) ||
          !EqOptExpr(x.values[i].high.get(), y.values[i].high.get()) ||
          !EqSpan(x.values[i].span, y.values[i].span,
                  "MatchValuePattern.span") ||
          x.values[i].exclusive != y.values[i].exclusive) {
        return Fail("MatchValuePattern mismatch");
      }
    }
    return true;
  }

  bool EqMatchArm(const MatchArm& x, const MatchArm& y) {
    arm_a.emplace(&x, static_cast<uint32_t>(arm_a.size()));
    arm_b.emplace(&y, static_cast<uint32_t>(arm_b.size()));
    if (!EqSpan(x.span, y.span, "MatchArm.span") || x.variant != y.variant ||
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
      return Fail("MatchArm mismatch");
    }
    for (size_t i = 0; i < x.types.size(); ++i) {
      if (!EqType(x.types[i], y.types[i])) {
        return false;
      }
    }
    for (size_t i = 0; i < x.values.size(); ++i) {
      if (!EqOptExpr(x.values[i].low.get(), y.values[i].low.get()) ||
          !EqOptExpr(x.values[i].high.get(), y.values[i].high.get()) ||
          !EqSpan(x.values[i].span, y.values[i].span, "arm.vp.span") ||
          x.values[i].exclusive != y.values[i].exclusive) {
        return Fail("MatchArm.value mismatch");
      }
    }
    if (x.pattern && !EqMatchPattern(*x.pattern, *y.pattern)) {
      return false;
    }
    for (size_t i = 0; i < x.payload_patterns.size(); ++i) {
      if ((x.payload_patterns[i] == nullptr) !=
              (y.payload_patterns[i] == nullptr) ||
          (x.payload_patterns[i] &&
           !EqMatchPattern(*x.payload_patterns[i], *y.payload_patterns[i]))) {
        return Fail("MatchArm.payload_pattern mismatch");
      }
    }
    for (size_t i = 0; i < x.alternatives.size(); ++i) {
      const auto& ax = x.alternatives[i];
      const auto& ay = y.alternatives[i];
      if (!EqSpan(ax.span, ay.span, "MatchArm.alt.span") ||
          ax.variant != ay.variant || ax.fields != ay.fields ||
          ax.bindings != ay.bindings || ax.positional != ay.positional ||
          ax.payload_patterns.size() != ay.payload_patterns.size()) {
        return Fail("MatchArm.alternative mismatch");
      }
      for (size_t j = 0; j < ax.payload_patterns.size(); ++j) {
        if ((ax.payload_patterns[j] == nullptr) !=
                (ay.payload_patterns[j] == nullptr) ||
            (ax.payload_patterns[j] &&
             !EqMatchPattern(*ax.payload_patterns[j],
                             *ay.payload_patterns[j]))) {
          return Fail("MatchArm.alt.payload_pattern mismatch");
        }
      }
    }
    return EqOptExpr(x.guard.get(), y.guard.get()) &&
           EqOptExpr(x.expr.get(), y.expr.get()) &&
           EqOptStmt(x.body.get(), y.body.get()) &&
           EqTargetPreds(x.target_conditions, y.target_conditions);
  }

  bool EqOptExpr(const Expr* x, const Expr* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return Fail("Expr null mismatch");
    }
    if (!x) {
      return true;
    }
    expr_a.emplace(x, static_cast<uint32_t>(expr_a.size()));
    expr_b.emplace(y, static_cast<uint32_t>(expr_b.size()));
    if (x->kind != y->kind || x->literal != y->literal ||
        !EqSpan(x->span, y->span, "Expr.span") || x->text != y->text ||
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
      return Fail("Expr field mismatch");
    }
    if (static_cast<bool>(x->constant) != static_cast<bool>(y->constant) ||
        (x->constant && *x->constant != *y->constant)) {
      return Fail("Expr.constant mismatch");
    }
    if (x->floating_constant.has_value() != y->floating_constant.has_value()) {
      return Fail("Expr.floating_constant presence mismatch");
    }
    if (x->floating_constant) {
      uint64_t ba = 0;
      uint64_t bb = 0;
      std::memcpy(&ba, &*x->floating_constant, sizeof(ba));
      std::memcpy(&bb, &*y->floating_constant, sizeof(bb));
      if (ba != bb) {
        return Fail("Expr.floating_constant bits mismatch");
      }
    }
    if (!EqType(x->type, y->type) ||
        x->cast_type.present() != y->cast_type.present() ||
        (x->cast_type.present() &&
         !EqType(x->cast_type.get(), y->cast_type.get())) ||
        !EqTypeArgs(x->type_args.get(), y->type_args.get()) ||
        !EqOptExpr(x->count.get(), y->count.get())) {
      return false;
    }
    for (size_t i = 0; i < x->args.size(); ++i) {
      if (!EqOptExpr(x->args[i].get(), y->args[i].get())) {
        return false;
      }
    }
    for (size_t i = 0; i < x->arms.size(); ++i) {
      if ((x->arms[i] == nullptr) != (y->arms[i] == nullptr) ||
          (x->arms[i] && !EqMatchArm(*x->arms[i], *y->arms[i]))) {
        return false;
      }
    }
    return true;
  }

  bool EqOptStmt(const Stmt* x, const Stmt* y) {
    if ((x == nullptr) != (y == nullptr)) {
      return Fail("Stmt null mismatch");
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
        !EqSpan(x->span, y->span, "Stmt.span") || x->name != y->name ||
        x->op != y->op || x->label != y->label ||
        (x->destructure == nullptr) != (y->destructure == nullptr) ||
        (x->const_for == nullptr) != (y->const_for == nullptr) ||
        !EqOptType(x->annotation, y->annotation) || !EqType(x->type, y->type) ||
        x->statements.size() != y->statements.size()) {
      return Fail("Stmt field mismatch");
    }
    if (x->destructure) {
      const auto& dx = *x->destructure;
      const auto& dy = *y->destructure;
      if (!EqType(dx.type, dy.type) || dx.fields != dy.fields ||
          dx.names != dy.names || dx.spans.size() != dy.spans.size() ||
          dx.indices != dy.indices || dx.arity != dy.arity ||
          dx.rest != dy.rest || dx.tuple != dy.tuple ||
          dx.allow_ref != dy.allow_ref) {
        return Fail("Stmt.destructure mismatch");
      }
      for (size_t i = 0; i < dx.spans.size(); ++i) {
        if (!EqSpan(dx.spans[i], dy.spans[i], "Stmt.destructure.span")) {
          return false;
        }
      }
    }
    if (x->const_for) {
      const auto& cx = *x->const_for;
      const auto& cy = *y->const_for;
      if (cx.kind != cy.kind || cx.var_name != cy.var_name ||
          !EqSpan(cx.var_span, cy.var_span, "const_for.var_span") ||
          cx.param_name != cy.param_name ||
          !EqGenericParams(cx.bounds, cy.bounds) ||
          cx.prefix_types.size() != cy.prefix_types.size() ||
          !EqType(cx.target_type, cy.target_type) ||
          !EqType(cx.field_type, cy.field_type) ||
          cx.parent_variant_symbol != cy.parent_variant_symbol) {
        return Fail("Stmt.const_for mismatch");
      }
      for (size_t i = 0; i < cx.prefix_types.size(); ++i) {
        if (!EqType(cx.prefix_types[i], cy.prefix_types[i])) {
          return false;
        }
      }
    }
    if (!EqOptExpr(x->expr.get(), y->expr.get()) ||
        !EqOptExpr(x->condition.get(), y->condition.get()) ||
        !EqOptExpr(x->place.get(), y->place.get())) {
      return false;
    }
    for (size_t i = 0; i < x->statements.size(); ++i) {
      if (!EqOptStmt(x->statements[i].get(), y->statements[i].get())) {
        return false;
      }
    }
    return EqOptStmt(x->body.get(), y->body.get()) &&
           EqOptStmt(x->otherwise.get(), y->otherwise.get()) &&
           EqOptStmt(x->init.get(), y->init.get()) &&
           EqOptStmt(x->increment.get(), y->increment.get());
  }

  bool EqFunction(const Function& a, const Function& b) {
    if (a.name != b.name || a.link_name != b.link_name ||
        !EqBuiltinAnns(a.annotations, b.annotations) ||
        !EqUserAnns(a.user_annotations, b.user_annotations) ||
        a.inline_hint != b.inline_hint ||
        a.destructor_target != b.destructor_target ||
        a.borrow_from != b.borrow_from ||
        a.borrow_from_fields != b.borrow_from_fields ||
        a.borrow_field != b.borrow_field || a.abi != b.abi ||
        a.dyn_slot != b.dyn_slot || a.borrow_source != b.borrow_source ||
        a.borrow_from_more != b.borrow_from_more ||
        !EqSpan(a.receiver_view_span, b.receiver_view_span, "fn.rv_span") ||
        a.receiver_view_entries != b.receiver_view_entries ||
        !EqSpan(a.span, b.span, "fn.span") ||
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
        !EqSpan(a.lazy_body, b.lazy_body, "fn.lazy_body") ||
        !EqSpan(a.doc, b.doc, "fn.doc") ||
        !EqGenericParams(a.generics, b.generics) ||
        !EqGenericParams(a.owner_bounds, b.owner_bounds) ||
        !EqSpan(a.owner_bounds_span, b.owner_bounds_span, "fn.ob_span") ||
        a.owner_generics != b.owner_generics ||
        !EqOptType(a.method_type, b.method_type) ||
        !EqOptType(a.receiver_path, b.receiver_path) ||
        !EqOptType(a.conformance_qualifier, b.conformance_qualifier) ||
        !EqType(a.result, b.result) ||
        a.parameters.size() != b.parameters.size() ||
        a.replaces_parameters != b.replaces_parameters ||
        !EqTargetPreds(a.target_conditions, b.target_conditions)) {
      return Fail("Function field mismatch");
    }
    for (size_t i = 0; i < a.parameters.size(); ++i) {
      const auto& px = a.parameters[i];
      const auto& py = b.parameters[i];
      if (px.name != py.name || !EqType(px.type, py.type) ||
          !EqSpan(px.span, py.span, "Param.span") ||
          px.mutable_binding != py.mutable_binding || px.symbol != py.symbol ||
          px.raw_address != py.raw_address || px.params != py.params ||
          px.pinning != py.pinning) {
        return Fail("Parameter mismatch");
      }
    }
    return EqOptStmt(a.body.get(), b.body.get());
  }

  bool EqField(const Field& a, const Field& b) {
    return a.name == b.name && EqType(a.type, b.type) &&
           EqSpan(a.span, b.span, "Field.span") &&
           a.public_symbol == b.public_symbol &&
           a.package_only == b.package_only &&
           EqSpan(a.doc, b.doc, "Field.doc") &&
           EqBuiltinAnns(a.annotations, b.annotations) &&
           EqUserAnns(a.user_annotations, b.user_annotations) &&
           a.has_default == b.has_default;
  }

  bool EqModule(const Module& a, const Module& b) {
    if (a.name != b.name ||
        !EqSpan(a.declared_std_root, b.declared_std_root, "std_root") ||
        !EqSpan(a.doc, b.doc, "Module.doc") || a.inactive != b.inactive ||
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
        !EqTargetPreds(a.target_conditions, b.target_conditions) ||
        a.embeds.size() != b.embeds.size() ||
        a.condition_blocks.size() != b.condition_blocks.size()) {
      return Fail("Module top-level field or count mismatch");
    }
    for (size_t i = 0; i < a.functions.size(); ++i) {
      if (!EqFunction(a.functions[i], b.functions[i])) {
        return false;
      }
    }
    for (size_t i = 0; i < a.constants.size(); ++i) {
      const auto& x = a.constants[i];
      const auto& y = b.constants[i];
      if (x.name != y.name || x.link_name != y.link_name ||
          !EqType(x.type, y.type) || !EqOptExpr(x.expr.get(), y.expr.get()) ||
          !EqSpan(x.span, y.span, "Constant.span") ||
          x.public_symbol != y.public_symbol || x.symbol != y.symbol ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          x.poisoned != y.poisoned || x.placeholder != y.placeholder ||
          x.late != y.late || !EqSpan(x.doc, y.doc, "Constant.doc")) {
        return Fail("Constant mismatch");
      }
    }
    for (size_t i = 0; i < a.aliases.size(); ++i) {
      const auto& x = a.aliases[i];
      const auto& y = b.aliases[i];
      if (x.name != y.name || !EqType(x.target, y.target) ||
          !EqSpan(x.span, y.span, "TypeAlias.span") ||
          x.public_symbol != y.public_symbol ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          !EqGenericParams(x.generics, y.generics) ||
          !EqOptType(x.resolved, y.resolved) ||
          !EqSpan(x.doc, y.doc, "TypeAlias.doc")) {
        return Fail("TypeAlias mismatch");
      }
    }
    for (size_t i = 0; i < a.imports.size(); ++i) {
      const auto& x = a.imports[i];
      const auto& y = b.imports[i];
      if (x.path != y.path || x.alias != y.alias ||
          !EqSpan(x.span, y.span, "Import.span") ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          x.public_symbol != y.public_symbol || x.c_header != y.c_header) {
        return Fail("Import mismatch");
      }
    }
    for (size_t i = 0; i < a.structures.size(); ++i) {
      const auto& x = a.structures[i];
      const auto& y = b.structures[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !EqSpan(x.span, y.span, "Structure.span") ||
          !EqSpan(x.doc, y.doc, "Structure.doc") || !EqType(x.type, y.type) ||
          x.fields.size() != y.fields.size() ||
          !EqGenericParams(x.generics, y.generics) ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          !EqBuiltinAnns(x.annotations, y.annotations) ||
          !EqUserAnns(x.user_annotations, y.user_annotations) ||
          x.public_symbol != y.public_symbol || x.c_layout != y.c_layout ||
          x.reflect != y.reflect || x.c_union != y.c_union ||
          x.ref_struct != y.ref_struct || x.tuple != y.tuple ||
          x.linear != y.linear || x.distinct != y.distinct ||
          x.c_enum != y.c_enum || x.c_opaque != y.c_opaque ||
          x.unsafe_share != y.unsafe_share ||
          x.unsafe_transfer != y.unsafe_transfer ||
          x.unsafe_reload_safe != y.unsafe_reload_safe ||
          x.c_enum_members.size() != y.c_enum_members.size()) {
        return Fail("Structure mismatch");
      }
      for (size_t j = 0; j < x.fields.size(); ++j) {
        if (!EqField(x.fields[j], y.fields[j])) {
          return false;
        }
      }
      for (size_t j = 0; j < x.c_enum_members.size(); ++j) {
        if (x.c_enum_members[j].name != y.c_enum_members[j].name ||
            x.c_enum_members[j].value != y.c_enum_members[j].value ||
            !EqSpan(x.c_enum_members[j].span, y.c_enum_members[j].span,
                    "ce.span")) {
          return Fail("CEnumMember mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.enumerations.size(); ++i) {
      const auto& x = a.enumerations[i];
      const auto& y = b.enumerations[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !EqType(x.type, y.type) || !EqSpan(x.span, y.span, "Enum.span") ||
          x.public_symbol != y.public_symbol ||
          !EqOptType(x.repr_type, y.repr_type) ||
          x.variants.size() != y.variants.size() ||
          !EqBuiltinAnns(x.annotations, y.annotations) ||
          !EqUserAnns(x.user_annotations, y.user_annotations) ||
          !EqGenericParams(x.generics, y.generics) ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          x.ref_enum != y.ref_enum || x.linear != y.linear ||
          x.unsafe_share != y.unsafe_share ||
          x.unsafe_transfer != y.unsafe_transfer ||
          x.unsafe_reload_safe != y.unsafe_reload_safe ||
          !EqSpan(x.doc, y.doc, "Enum.doc")) {
        return Fail("Enumeration mismatch");
      }
      for (size_t j = 0; j < x.variants.size(); ++j) {
        const auto& vx = x.variants[j];
        const auto& vy = y.variants[j];
        if (vx.name != vy.name || !EqSpan(vx.span, vy.span, "Variant.span") ||
            vx.fields.size() != vy.fields.size() ||
            !EqSpan(vx.doc, vy.doc, "v.doc") || vx.wraps != vy.wraps ||
            !EqTargetPreds(vx.target_conditions, vy.target_conditions) ||
            vx.inactive != vy.inactive ||
            !EqUserAnns(vx.user_annotations, vy.user_annotations) ||
            !EqOptExpr(vx.discriminant.get(), vy.discriminant.get()) ||
            vx.has_discriminant != vy.has_discriminant ||
            vx.discriminant_value != vy.discriminant_value) {
          return Fail("Variant mismatch");
        }
        for (size_t k = 0; k < vx.fields.size(); ++k) {
          if (!EqField(vx.fields[k], vy.fields[k])) {
            return false;
          }
        }
      }
    }
    for (size_t i = 0; i < a.globals.size(); ++i) {
      const auto& x = a.globals[i];
      const auto& y = b.globals[i];
      if (x.name != y.name || !EqSpan(x.span, y.span, "Global.span") ||
          !EqOptType(x.annotation, y.annotation) ||
          !EqOptExpr(x.initializer.get(), y.initializer.get()) ||
          !EqType(x.type, y.type) || x.link_name != y.link_name ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          !EqBuiltinAnns(x.annotations, y.annotations) ||
          !EqUserAnns(x.user_annotations, y.user_annotations) ||
          x.mutable_binding != y.mutable_binding ||
          x.public_symbol != y.public_symbol || x.c_extern != y.c_extern ||
          x.dllimport != y.dllimport || x.is_static != y.is_static ||
          x.per_thread != y.per_thread || !EqSpan(x.doc, y.doc, "Global.doc")) {
        return Fail("Global mismatch");
      }
    }
    for (size_t i = 0; i < a.interfaces.size(); ++i) {
      const auto& x = a.interfaces[i];
      const auto& y = b.interfaces[i];
      if (x.name != y.name || x.module_name != y.module_name ||
          !EqSpan(x.span, y.span, "Interface.span") ||
          x.public_symbol != y.public_symbol ||
          !EqGenericParams(x.generics, y.generics) ||
          x.requirements.size() != y.requirements.size() ||
          x.types.size() != y.types.size() ||
          x.constants.size() != y.constants.size() ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          x.unsafe_interface != y.unsafe_interface ||
          !EqSpan(x.doc, y.doc, "Interface.doc") ||
          !EqBuiltinAnns(x.annotations, y.annotations)) {
        return Fail("Interface mismatch");
      }
      for (size_t j = 0; j < x.requirements.size(); ++j) {
        if (!EqFunction(x.requirements[j], y.requirements[j])) {
          return false;
        }
      }
      for (size_t j = 0; j < x.types.size(); ++j) {
        const auto& tx = x.types[j];
        const auto& ty = y.types[j];
        if (tx.name != ty.name || !EqOptType(tx.type, ty.type) ||
            !EqSpan(tx.span, ty.span, "at.span") || tx.ref != ty.ref ||
            tx.head != ty.head || !EqGenericParams(tx.bound, ty.bound)) {
          return Fail("AssociatedType mismatch");
        }
      }
      for (size_t j = 0; j < x.constants.size(); ++j) {
        const auto& cx = x.constants[j];
        const auto& cy = y.constants[j];
        if (cx.name != cy.name || !EqType(cx.type, cy.type) ||
            !EqSpan(cx.span, cy.span, "ac.span") || cx.head != cy.head) {
          return Fail("AssociatedConst mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.conformances.size(); ++i) {
      const auto& x = a.conformances[i];
      const auto& y = b.conformances[i];
      if (!EqType(x.interface_type, y.interface_type) ||
          !EqType(x.target, y.target) || !EqSpan(x.span, y.span, "cd.span") ||
          !EqSpan(x.statement_span, y.statement_span, "cd.statement_span") ||
          x.unsafe_marker != y.unsafe_marker || x.negated != y.negated ||
          x.statement != y.statement ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          !EqGenericParams(x.statement_generics, y.statement_generics) ||
          x.owner != y.owner || x.owner_enumeration != y.owner_enumeration) {
        return Fail("ConformanceDecl mismatch");
      }
    }
    for (size_t i = 0; i < a.associated_definitions.size(); ++i) {
      const auto& x = a.associated_definitions[i];
      const auto& y = b.associated_definitions[i];
      if (!EqType(x.owner, y.owner) || !EqOptType(x.interface, y.interface) ||
          x.name != y.name || !EqType(x.type, y.type) ||
          !EqSpan(x.span, y.span, "ad.span") ||
          !EqTargetPreds(x.target_conditions, y.target_conditions) ||
          x.statement != y.statement) {
        return Fail("AssociatedDefinition mismatch");
      }
    }
    for (size_t i = 0; i < a.static_asserts.size(); ++i) {
      const auto& x = a.static_asserts[i];
      const auto& y = b.static_asserts[i];
      if (!EqOptExpr(x.expr.get(), y.expr.get()) ||
          !EqSpan(x.span, y.span, "sa.span") ||
          !EqTargetPreds(x.target_conditions, y.target_conditions)) {
        return Fail("StaticAssertion mismatch");
      }
    }
    // Verify internal pointer links resolve to identical traversal IDs.
    for (size_t i = 0; i < a.embeds.size(); ++i) {
      if (a.embeds[i].start != b.embeds[i].start ||
          (a.embeds[i].node == nullptr) != (b.embeds[i].node == nullptr)) {
        return Fail("EmbedSite mismatch");
      }
      if (a.embeds[i].node) {
        const auto ia = expr_a.find(a.embeds[i].node);
        const auto ib = expr_b.find(b.embeds[i].node);
        if (ia == expr_a.end() || ib == expr_b.end() ||
            ia->second != ib->second) {
          return Fail("EmbedSite node ID mismatch");
        }
      }
    }
    for (size_t i = 0; i < a.condition_blocks.size(); ++i) {
      const auto& ca = a.condition_blocks[i];
      const auto& cb = b.condition_blocks[i];
      if (ca.start != cb.start ||
          !EqTargetPreds(ca.conditions, cb.conditions) ||
          (ca.block == nullptr) != (cb.block == nullptr) ||
          (ca.match == nullptr) != (cb.match == nullptr) ||
          (ca.arm == nullptr) != (cb.arm == nullptr)) {
        return Fail("ConditionBlock mismatch");
      }
      if (ca.block) {
        const auto ia = stmt_a.find(ca.block);
        const auto ib = stmt_b.find(cb.block);
        if (ia == stmt_a.end() || ib == stmt_b.end() ||
            ia->second != ib->second) {
          return Fail("ConditionBlock.block ID mismatch");
        }
      }
      if (ca.match) {
        const auto ia = expr_a.find(ca.match);
        const auto ib = expr_b.find(cb.match);
        if (ia == expr_a.end() || ib == expr_b.end() ||
            ia->second != ib->second) {
          return Fail("ConditionBlock.match ID mismatch");
        }
      }
      if (ca.arm) {
        const auto ia = arm_a.find(ca.arm);
        const auto ib = arm_b.find(cb.arm);
        if (ia == arm_a.end() || ib == arm_b.end() ||
            ia->second != ib->second) {
          return Fail("ConditionBlock.arm ID mismatch");
        }
      }
    }
    return true;
  }
};

}  // namespace

bool ParsedModulesEquivalent(const Module& a, const Module& b,
                             std::string* mismatch) {
  EquivChecker checker{mismatch, {}, {}, {}, {}, {}, {}};
  return checker.EqModule(a, b);
}

}  // namespace Agni
