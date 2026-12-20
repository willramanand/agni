#include "borrow/PinningInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/Cfg.hpp"
#include "diagnostic_rules.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::pinning::detail {

FunctionPinChecker::FunctionPinChecker(const Program& program, const FixedIndex& fixed,
                   const FnLookup& lookup, const PinParamOverride* overrides,
                   Source& source, const Function& fn)
    : program(program),
      fixed(fixed),
      lookup(lookup),
      overrides(overrides),
      source(source),
      fn(fn) {
  for (const auto& p : fn.parameters) {
    if (p.symbol >= 0) {
      symbol_types[p.symbol] = p.type;
      symbol_names[p.symbol] = p.name;
    }
  }
  for (size_t i = 0; i < fn.parameters.size(); ++i) {
    if (fn.parameters[i].symbol >= 0 &&
        is_pin_parameter(program, lookup, overrides, &fn, i) &&
        fn.parameters[i].type.form == Type::MutableReference &&
        fn.parameters[i].type.element) {
      entry_must_pin_refs.insert(fn.parameters[i].symbol);
      if (is_pin_kind_unsafe_for_move(classify_type(
              program, fixed, *fn.parameters[i].type.element, &fn))) {
        entry_pin_refs.emplace(fn.parameters[i].symbol,
                               PinRefInfo{fn.parameters[i].span});
      }
    }
  }
}

void FunctionPinChecker::run() {
  if (!fn.body) {
    return;
  }
  borrow_cfg::Forward cfg = borrow_cfg::build_forward(*fn.body);
  const auto ranks = borrow_cfg::forward_rank(cfg);
  std::vector<uint32_t> order;
  order.reserve(cfg.blocks.size());
  for (uint32_t b = 0; b < cfg.blocks.size(); ++b) {
    if (ranks[b] != UINT32_MAX) {
      order.push_back(b);
    }
  }
  std::sort(order.begin(), order.end(),
            [&](uint32_t a, uint32_t b) { return ranks[a] < ranks[b]; });

  std::vector<FlowState> block_in(cfg.blocks.size());
  std::vector<FlowState> block_out(cfg.blocks.size());
  std::vector<uint8_t> has_out(cfg.blocks.size(), 0);
  if (!cfg.blocks.empty()) {
    block_in[0].pin_refs = entry_pin_refs;
    block_in[0].must_pin_refs = entry_must_pin_refs;
    block_in[0].unsafe_depth = (fn.body && fn.body->unsafe_block) ? 1 : 0;
  }

  // Per-block outgoing match/if-let binding state propagated along outgoing
  // edges.
  std::vector<bool> blk_match_pin(cfg.blocks.size(), false);
  std::vector<bool> blk_match_must_pin(cfg.blocks.size(), false);
  std::vector<std::vector<TrackedPlace>> blk_match_places(cfg.blocks.size());

  // Fixed-point forward CFG pass (check only on final pass once state
  // stabilizes).
  bool changed = true;
  size_t iter = 0;
  const size_t max_iters = cfg.blocks.size() * 4 + 8;
  while (changed && iter < max_iters) {
    changed = false;
    ++iter;
    for (const uint32_t b : order) {
      FlowState in_state;
      if (b == 0) {
        in_state.pin_refs = entry_pin_refs;
        in_state.must_pin_refs = entry_must_pin_refs;
        in_state.unsafe_depth = (fn.body && fn.body->unsafe_block) ? 1 : 0;
      } else {
        bool have_pred = false;
        for (const auto& edge : cfg.block_predecessors(b)) {
          if (edge.from >= block_out.size() || !has_out[edge.from]) {
            continue;
          }
          FlowState edge_state = block_out[edge.from];
          const auto& pred = cfg.blocks[edge.from];
          if (pred.branch == borrow_cfg::ForwardBlock::If && pred.stmt &&
              pred.stmt->kind == Stmt::IfLet && edge.index == 0) {
            apply_if_let_binding(*pred.stmt, blk_match_pin[edge.from],
                                 blk_match_must_pin[edge.from],
                                 blk_match_places[edge.from], edge_state);
          } else if (pred.branch == borrow_cfg::ForwardBlock::Match &&
                     pred.stmt && pred.stmt->expr &&
                     edge.index < pred.stmt->expr->arms.size() &&
                     pred.stmt->expr->arms[edge.index]) {
            bind_arm_patterns(*pred.stmt->expr->arms[edge.index],
                              blk_match_pin[edge.from],
                              blk_match_must_pin[edge.from],
                              blk_match_places[edge.from], edge_state);
          }
          if (!have_pred) {
            in_state = std::move(edge_state);
            have_pred = true;
          } else {
            in_state.join_from(edge_state);
          }
        }
      }
      FlowState cur = in_state;
      last_match_scrutinee_pin = false;
      last_match_scrutinee_must_pin = false;
      last_match_scrutinee_places.clear();
      run_block(cfg, cfg.blocks[b], cur, false);
      if (!has_out[b] || !(cur == block_out[b]) ||
          !(in_state == block_in[b]) ||
          blk_match_pin[b] != last_match_scrutinee_pin ||
          blk_match_must_pin[b] != last_match_scrutinee_must_pin ||
          !FlowState::origin_list_eq(blk_match_places[b],
                                     last_match_scrutinee_places)) {
        block_in[b] = std::move(in_state);
        block_out[b] = std::move(cur);
        blk_match_pin[b] = last_match_scrutinee_pin;
        blk_match_must_pin[b] = last_match_scrutinee_must_pin;
        blk_match_places[b] = last_match_scrutinee_places;
        has_out[b] = 1;
        changed = true;
      }
    }
  }

  // Final deterministic pass emitting diagnostics along reachable blocks in
  // rank order.
  for (const uint32_t b : order) {
    FlowState cur = block_in[b];
    run_block(cfg, cfg.blocks[b], cur, true);
  }
}


void FunctionPinChecker::emit(const diagnostic_rules::Rule& rule, Span span, std::string msg,
          std::string op, std::string note, std::string place,
          Span origin_span, std::string origin_msg) {
  const uint64_t key = (static_cast<uint64_t>(span.m_Start) << 32) ^
                       static_cast<uint64_t>(span.m_End) ^
                       std::hash<std::string_view>{}(rule.name);
  if (!emitted_keys.insert(key).second) {
    return;
  }
  auto d = diagnostic_rules::error(source, rule, span, std::move(msg),
                                   std::move(op), std::move(note));
  if (d.m_Facts) {
    d.m_Facts->m_Place = std::move(place);
    if (origin_span.m_Start < origin_span.m_End &&
        origin_span.m_End <= source.m_Text.size()) {
      d.m_Facts->m_Origin.push_back(
          {"pin", source.Locate(origin_span), std::move(origin_msg)});
    }
  }
  source.m_Diagnostics.push_back(std::move(d));
}

const Function* FunctionPinChecker::resolve_callee(const Expr& e) const {
  if (e.instance_call && e.instance_call->generic) {
    return e.instance_call->generic;
  }
  if (!e.link_name.Empty()) {
    if (const auto it = lookup.by_link.find(e.link_name);
        it != lookup.by_link.end()) {
      return it->second;
    }
  }
  if (!e.text.empty()) {
    if (const auto it = lookup.by_name.find(e.text);
        it != lookup.by_name.end()) {
      return it->second;
    }
  }
  return nullptr;
}

// Attempts to build a tracked place chain for `e` under P1.
// Returns false if `e` passes through an untracked indirection (index_mut
// call, cell, plain
// `&mut`, raw pointer outside `unsafe`).
bool FunctionPinChecker::extract_tracked_place(const Expr& e, const FlowState& state,
                           TrackedPlace& out,
                           bool allow_unpinned_raw_in_unsafe,
                           bool allow_ref_origin) const {
  switch (e.kind) {
    case Expr::Name:
      if (e.symbol >= 0 && e.link_name.Empty()) {
        out.symbol = e.symbol;
        out.steps.clear();
        out.pinned_at = e.span;
        return true;
      }
      return false;
    case Expr::Member:
      if (!e.args.empty() && e.args[0]) {
        if (!extract_tracked_place(*e.args[0], state, out,
                                   allow_unpinned_raw_in_unsafe,
                                   allow_ref_origin)) {
          return false;
        }
        out.steps.push_back({PlaceStep::Kind::Field, e.text});
        out.pinned_at = e.span;
        return true;
      }
      return false;
    case Expr::Index:
      // Only fixed-size array indexing (`Type::Array`, non-slice) is
      // structurally tracked.
      if (!e.args.empty() && e.args[0] &&
          e.args[0]->type.form == Type::Array &&
          e.args[0]->type.length != Type::unsized) {
        if (!extract_tracked_place(*e.args[0], state, out,
                                   allow_unpinned_raw_in_unsafe,
                                   allow_ref_origin)) {
          return false;
        }
        out.steps.push_back({PlaceStep::Kind::ArrayElem, ""});
        out.pinned_at = e.span;
        return true;
      }
      return false;
    case Expr::Dereference:
      if (!e.args.empty() && e.args[0]) {
        const Expr& ptr = *e.args[0];
        Type ptr_type = ptr.type;
        if (ptr_type.form == Type::Named && ptr_type.name.empty() &&
            ptr.kind == Expr::Name && ptr.symbol >= 0) {
          if (const auto sit = symbol_types.find(ptr.symbol);
              sit != symbol_types.end()) {
            ptr_type = sit->second;
          }
        }
        if (ptr_type.form == Type::Owner) {
          if (!extract_tracked_place(ptr, state, out,
                                     allow_unpinned_raw_in_unsafe,
                                     allow_ref_origin)) {
            return false;
          }
          out.steps.push_back({PlaceStep::Kind::DerefOwn, ""});
          out.pinned_at = e.span;
          return true;
        }
        if (ptr_type.form == Type::MutableReference &&
            ptr.kind == Expr::Name && ptr.symbol >= 0 &&
            (allow_ref_origin ? (state.must_pin_refs.contains(ptr.symbol) ||
                                 state.ref_origins.contains(ptr.symbol))
                              : state.pin_refs.contains(ptr.symbol))) {
          out.symbol = ptr.symbol;
          out.steps = {{PlaceStep::Kind::DerefPinRef, ""}};
          out.pinned_at = e.span;
          return true;
        }
        if (allow_unpinned_raw_in_unsafe && state.unsafe_depth > 0 &&
            (ptr_type.form == Type::Pointer ||
             ptr_type.form == Type::ConstPointer)) {
          if (extract_tracked_place(ptr, state, out,
                                    allow_unpinned_raw_in_unsafe,
                                    allow_ref_origin)) {
            out.steps.push_back({PlaceStep::Kind::DerefPinRef, "raw"});
            out.pinned_at = e.span;
            return true;
          }
        }
      }
      return false;
    case Expr::Cast:
      if (!e.args.empty() && e.args[0] && e.args[0]->is_place) {
        return extract_tracked_place(*e.args[0], state, out,
                                     allow_unpinned_raw_in_unsafe,
                                     allow_ref_origin);
      }
      return false;
    default:
      return false;
  }
}


std::vector<TrackedPlace> FunctionPinChecker::project_origins(
    const std::vector<TrackedPlace>& bases,
    const std::vector<PlaceStep>& tail) {
  std::vector<TrackedPlace> out;
  out.reserve(bases.size());
  for (const auto& b : bases) {
    TrackedPlace p = b;
    p.steps.insert(p.steps.end(), tail.begin(), tail.end());
    out.push_back(std::move(p));
  }
  return out;
}

// Records `place` as pinned, also propagating through all `ref_origins` if
// rooted at `DerefPinRef`.
void FunctionPinChecker::record_pinning_place(TrackedPlace place, Span pinned_at,
                          FlowState& state) const {
  place.pinned_at = pinned_at;
  if (!place.steps.empty() &&
      place.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
    if (const auto it = state.ref_origins.find(place.symbol);
        it != state.ref_origins.end()) {
      for (const auto& base : it->second) {
        TrackedPlace resolved = base;
        resolved.steps.insert(resolved.steps.end(), place.steps.begin() + 1,
                              place.steps.end());
        resolved.pinned_at = pinned_at;
        state.add_pinned(std::move(resolved));
      }
    }
    if (place.symbol >= 0) {
      state.pin_refs.try_emplace(place.symbol, PinRefInfo{pinned_at});
      state.must_pin_refs.insert(place.symbol);
    }
  }
  state.add_pinned(std::move(place));
}

// Checks whether `p` extracted from `target` conflicts with an active pin or
// `DerefPinRef`.
void FunctionPinChecker::check_tracked_place_move(const Expr& target, const TrackedPlace& p,
                              Span diag_span, const FlowState& state,
                              bool emit_diags) {
  if (!p.steps.empty() && p.steps[0].kind == PlaceStep::Kind::DerefPinRef &&
      is_pin_kind_unsafe_for_move(
          classify_type(program, fixed, target.type, &fn))) {
    if (emit_diags) {
      const auto ref_it = state.pin_refs.find(p.symbol);
      const Span orig_span =
          ref_it != state.pin_refs.end() ? ref_it->second.pinned_at : Span{};
      emit(diagnostic_rules::pin_move, diag_span,
           "cannot move pinned value through reference", "pin.move",
           "Values behind a pinned '&mut' cannot be moved or swapped out.",
           target.text, orig_span,
           orig_span.m_End > orig_span.m_Start ? "pinned here" : "");
    }
    return;
  }
  const TrackedPlace* pinned = state.find_overlap(p);
  if (!pinned && p.symbol >= 0 && !p.steps.empty() &&
      p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
    if (const auto it = state.ref_origins.find(p.symbol);
        it != state.ref_origins.end()) {
      for (const auto& base : it->second) {
        TrackedPlace resolved = base;
        resolved.steps.insert(resolved.steps.end(), p.steps.begin() + 1,
                              p.steps.end());
        pinned = state.find_overlap(resolved);
        if (pinned) {
          break;
        }
      }
    }
  }
  if (pinned && emit_diags) {
    const auto name_it = symbol_names.find(p.symbol);
    const std::string label =
        name_it != symbol_names.end() ? name_it->second : target.text;
    emit(diagnostic_rules::pin_move, diag_span,
         "cannot move '" + label + "' after it has been pinned", "pin.move",
         "A pinned value must remain at its address until overwritten or "
         "dropped in place.",
         label, pinned->pinned_at, "pinned here");
  }
}

// Detects dereference rooted directly inside an `own T` handle (`*b`,
// `(*b).field`, ...).
bool FunctionPinChecker::rooted_inside_own(const Expr& e) const {
  const Expr* cur = &e;
  while (cur) {
    if (cur->kind == Expr::Dereference && !cur->args.empty() &&
        cur->args[0]) {
      if (cur->args[0]->type.form == Type::Owner) {
        return true;
      }
      cur = cur->args[0].get();
      continue;
    }
    if ((cur->kind == Expr::Member || cur->kind == Expr::Index) &&
        !cur->args.empty()) {
      cur = cur->args[0].get();
      continue;
    }
    break;
  }
  return false;
}

bool FunctionPinChecker::eval_expr(const Expr& e, FlowState& state, bool emit_diags) {
  return eval_expr_ext(e, state, emit_diags).is_pin_ref;
}

// Evaluates `e` in forward order and returns pin-ref status and tracked place
// origin.
FunctionPinChecker::ExprValue FunctionPinChecker::eval_expr_ext(const Expr& e, FlowState& state, bool emit_diags) {
  switch (e.kind) {
    case Expr::Borrow: {
      if (e.args.empty() || !e.args[0]) {
        return {};
      }
      const bool is_mut = e.type.form == Type::MutableReference ||
                          (e.type.form == Type::Named &&
                           e.type.name.empty() && e.text == "&mut");
      const Expr& target = *e.args[0];
      if (!is_mut) {
        eval_expr_ext(target, state, emit_diags);
        return {};
      }
      TrackedPlace p;
      bool is_pin = false;
      bool must_pin = false;
      std::vector<TrackedPlace> origins;
      if (extract_tracked_place(target, state, p, true, true)) {
        if (!p.steps.empty() &&
            p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
          is_pin = state.pin_refs.contains(p.symbol);
          must_pin = state.must_pin_refs.contains(p.symbol);
          if (const auto it = state.ref_origins.find(p.symbol);
              it != state.ref_origins.end()) {
            std::vector<PlaceStep> tail(p.steps.begin() + 1, p.steps.end());
            origins = project_origins(it->second, tail);
            if (!origins.empty() &&
                std::ranges::all_of(origins, [&](const TrackedPlace& op) {
                  return state.find_overlap(op) != nullptr;
                })) {
              is_pin = true;
              must_pin = true;
            } else if (std::ranges::any_of(
                           origins, [&](const TrackedPlace& op) {
                             return state.find_overlap(op) != nullptr;
                           })) {
              is_pin = true;
            }
          }
        } else {
          origins.push_back(p);
          is_pin = state.find_overlap(p) != nullptr;
          must_pin = is_pin;
        }
      } else {
        const Expr* cur = &target;
        while ((cur->kind == Expr::Member || cur->kind == Expr::Index) &&
               !cur->args.empty() && cur->args[0]) {
          for (size_t k = 1; k < cur->args.size(); ++k) {
            if (cur->args[k]) {
              eval_expr_ext(*cur->args[k], state, emit_diags);
            }
          }
          cur = cur->args[0].get();
        }
        if (cur->kind == Expr::Dereference && !cur->args.empty() &&
            cur->args[0] && cur->type.form != Type::Owner) {
          const ExprValue base =
              eval_expr_ext(*cur->args[0], state, emit_diags);
          is_pin = base.is_pin_ref;
          must_pin = base.must_pin_ref;
          origins = base.ref_origins;
        } else {
          eval_expr_ext(target, state, emit_diags);
        }
      }
      std::optional<Type> pointee_opt;
      if (e.type.element) {
        pointee_opt = *e.type.element;
      } else if (is_mut && target.kind == Expr::Dereference &&
                 !target.args.empty() && target.args[0] &&
                 target.args[0]->kind == Expr::Name &&
                 target.args[0]->symbol >= 0) {
        if (const auto sit = symbol_types.find(target.args[0]->symbol);
            sit != symbol_types.end() && sit->second.element) {
          pointee_opt = *sit->second.element;
        }
      } else if (is_mut && target.kind == Expr::Name && target.symbol >= 0) {
        if (const auto sit = symbol_types.find(target.symbol);
            sit != symbol_types.end()) {
          pointee_opt = sit->second;
        }
      }
      if (!pointee_opt || !is_pin_kind_unsafe_for_move(classify_type(
                              program, fixed, *pointee_opt, &fn))) {
        is_pin = false;
        must_pin = false;
      }
      return {is_pin, must_pin, std::move(origins)};
    }
    case Expr::Move: {
      if (e.args.empty() || !e.args[0]) {
        return {};
      }
      const Expr& target = *e.args[0];
      if (target.type.form == Type::MutableReference) {
        return eval_expr_ext(target, state, emit_diags);
      }
      // P2: Moving a Fixed/MaybeFixed value out of an `own T` box is always
      // illegal.
      if (rooted_inside_own(target) &&
          is_pin_kind_unsafe_for_move(
              classify_type(program, fixed, target.type, &fn))) {
        if (emit_diags) {
          emit(diagnostic_rules::pin_own_unbox, e.span,
               "cannot move 'fixed' value out of 'own " +
                   target.type.name.str() +
                   "'; drop or overwrite in place instead",
               "pin.move",
               "An 'own' allocation may hold a self-referential frame whose "
               "heap "
               "address must stay fixed until in-place overwrite or drop.",
               target.text);
        }
        return {};
      }
      TrackedPlace p;
      if (extract_tracked_place(target, state, p, false)) {
        check_tracked_place_move(target, p, e.span, state, emit_diags);
        return {};
      }
      // Dereference through pin-ref expression `*get_pin_ref()` or
      // `(*get_pin_ref()).op`.
      const Expr* cur = &target;
      while ((cur->kind == Expr::Member || cur->kind == Expr::Index) &&
             !cur->args.empty() && cur->args[0]) {
        for (size_t k = 1; k < cur->args.size(); ++k) {
          if (cur->args[k]) {
            eval_expr_ext(*cur->args[k], state, emit_diags);
          }
        }
        cur = cur->args[0].get();
      }
      if (cur->kind == Expr::Dereference && !cur->args.empty() &&
          cur->args[0]) {
        const ExprValue base =
            eval_expr_ext(*cur->args[0], state, emit_diags);
        if (base.is_pin_ref && is_pin_kind_unsafe_for_move(classify_type(
                                   program, fixed, target.type, &fn))) {
          if (emit_diags) {
            emit(diagnostic_rules::pin_move, e.span,
                 "cannot move pinned value through reference", "pin.move",
                 "Values behind a pinned '&mut' cannot be moved or swapped "
                 "out.",
                 target.text);
          }
        }
        return {};
      }
      eval_expr_ext(target, state, emit_diags);
      return {};
    }
    case Expr::Await: {
      if (!e.args.empty() && e.args[0]) {
        const Expr& op = *e.args[0];
        // P1: Only place operands (`op.is_place`) must resolve to tracked
        // storage; rvalues (`await f()`, `await move x`, `await try g()`)
        // live in frame slots.
        if (op.is_place) {
          TrackedPlace p;
          if (extract_tracked_place(op, state, p, true, true)) {
            record_pinning_place(std::move(p), e.span, state);
          } else {
            if (op.kind == Expr::Name && op.symbol >= 0 &&
                (state.must_pin_refs.contains(op.symbol) ||
                 state.ref_origins.contains(op.symbol))) {
              // awaiting via deref of a tracked pin-ref is fine
            } else if (emit_diags) {
              emit(diagnostic_rules::pin_untracked, op.span,
                   "cannot pin value reached through non-tracked place "
                   "(indexing, "
                   "interior cell, or unpinned '&mut')",
                   "pin.await",
                   "Only stack locals, structural fields/arrays, and 'own' "
                   "dereferences keep a fixed address across awaits.",
                   op.text);
            }
            eval_expr_ext(op, state, emit_diags);
          }
        } else {
          eval_expr_ext(op, state, emit_diags);
        }
      } else {
        for (const auto& a : e.args) {
          if (a) {
            eval_expr_ext(*a, state, emit_diags);
          }
        }
      }
      return {};
    }
    case Expr::Call:
    case Expr::MethodCall: {
      const Function* callee = resolve_callee(e);
      const size_t n = e.args.size();
      std::vector<ExprValue> arg_vals(n);

      // Evaluate arguments (respecting two-phase `operands_first` evaluation
      // order when set).
      auto eval_arg = [&](size_t i) {
        if (i >= n || !e.args[i]) {
          return;
        }
        const Expr& arg = *e.args[i];
        const bool param_pins =
            is_pin_parameter(program, lookup, overrides, callee, i, &e);
        if (param_pins) {
          if (arg.kind == Expr::Borrow && !arg.args.empty() && arg.args[0]) {
            const Expr& place_expr = *arg.args[0];
            TrackedPlace p;
            if (extract_tracked_place(place_expr, state, p, true, true)) {
              std::vector<TrackedPlace> origins;
              if (!p.steps.empty() &&
                  p.steps[0].kind == PlaceStep::Kind::DerefPinRef) {
                if (const auto it = state.ref_origins.find(p.symbol);
                    it != state.ref_origins.end()) {
                  std::vector<PlaceStep> tail(p.steps.begin() + 1,
                                              p.steps.end());
                  origins = project_origins(it->second, tail);
                }
              } else {
                origins.push_back(p);
              }
              if (is_pin_kind_unsafe_for_move(
                      classify_type(program, fixed, place_expr.type, &fn))) {
                record_pinning_place(std::move(p), arg.span, state);
              }
              arg_vals[i] = {true, true, std::move(origins)};
              return;
            }
            const ExprValue val = eval_expr_ext(arg, state, emit_diags);
            if (val.must_pin_ref || !val.ref_origins.empty()) {
              if (is_pin_kind_unsafe_for_move(
                      classify_type(program, fixed, place_expr.type, &fn))) {
                for (const auto& orig : val.ref_origins) {
                  record_pinning_place(orig, arg.span, state);
                }
              }
              arg_vals[i] = {true, true, val.ref_origins};
              return;
            }
            if (emit_diags) {
              emit(diagnostic_rules::pin_untracked, arg.span,
                   "cannot pin value reached through non-tracked place "
                   "(indexing, "
                   "interior cell, or unpinned '&mut')",
                   "pin.call",
                   "Pinning requires a tracked local, field, fixed array "
                   "slot, or "
                   "'own' allocation.",
                   place_expr.text);
            }
            return;
          }
          // Passing an existing `&mut T` variable to a `pin` parameter
          // requires a guaranteed pin-ref (`must_pin_refs`) or all-path
          // tracked `ref_origins`.
          const ExprValue val = eval_expr_ext(arg, state, emit_diags);
          if (val.must_pin_ref || !val.ref_origins.empty()) {
            if (is_pin_kind_unsafe_for_move(classify_type(
                    program, fixed,
                    arg.type.element ? *arg.type.element : arg.type, &fn))) {
              for (const auto& orig : val.ref_origins) {
                record_pinning_place(orig, arg.span, state);
              }
              if (arg.kind == Expr::Name && arg.symbol >= 0) {
                state.pin_refs.try_emplace(arg.symbol, PinRefInfo{arg.span});
                state.must_pin_refs.insert(arg.symbol);
              }
            }
            arg_vals[i] = {true, true, val.ref_origins};
            return;
          }
          if (emit_diags &&
              is_pin_kind_unsafe_for_move(classify_type(
                  program, fixed,
                  arg.type.element ? *arg.type.element : arg.type, &fn))) {
            emit(diagnostic_rules::pin_untracked, arg.span,
                 "cannot pin value reached through non-tracked place "
                 "(indexing, "
                 "interior cell, or unpinned '&mut')",
                 "pin.call",
                 "An unpinned '&mut' reference cannot be promoted into a "
                 "'pin' "
                 "parameter.",
                 arg.text);
          }
          return;
        }

        // Non-`pin` parameter:
        const ExprValue val = eval_expr_ext(arg, state, emit_diags);
        arg_vals[i] = val;

        // By-value pass of a pinned place (or `*own_box` of Fixed/MaybeFixed)
        // without explicit `Expr::Move` wrapper: enforce base no-move and P2.
        if (callee && i < callee->parameters.size() &&
            callee->parameters[i].type.form != Type::SharedReference &&
            callee->parameters[i].type.form != Type::MutableReference &&
            arg.kind != Expr::Move) {
          if (rooted_inside_own(arg) &&
              is_pin_kind_unsafe_for_move(
                  classify_type(program, fixed, arg.type, &fn))) {
            if (emit_diags) {
              emit(diagnostic_rules::pin_own_unbox, arg.span,
                   "cannot move 'fixed' value out of 'own " +
                       arg.type.name.str() +
                       "'; drop or overwrite in place instead",
                   "pin.move",
                   "An 'own' allocation may hold a self-referential frame "
                   "whose "
                   "heap address must stay fixed until in-place overwrite or "
                   "drop.",
                   arg.text);
            }
            return;
          }
          TrackedPlace moved;
          if (extract_tracked_place(arg, state, moved, false)) {
            check_tracked_place_move(arg, moved, arg.span, state, emit_diags);
            return;
          }
        }

        // P4: storing `&mut Fixed` pin-ref into a generic value parameter (`T
        // = &mut Op`, e.g. `select_refs(&mut a, &mut b)`) is forbidden.
        if (val.is_pin_ref && callee && i < callee->parameters.size() &&
            callee->parameters[i].type.form == Type::Parameter) {
          if (emit_diags) {
            emit(diagnostic_rules::pin_store_ref, arg.span,
                 "cannot store a pinned reference inside a struct, enum, "
                 "closure, or "
                 "generic value argument",
                 "pin.store-ref",
                 "Generic value parameters may store references out of flow "
                 "tracking.",
                 arg.text);
          }
          return;
        }

        // Base no-move: passing a pin-ref to a non-`pin` `&mut` parameter
        // (`memory::replace`). Inside `unsafe` blocks, library primitives
        // (e.g. `GroupSpawn.poll` moving unpolled `pending`) uphold the
        // pinning invariant explicitly.
        if (val.is_pin_ref && state.unsafe_depth == 0 &&
            arg.type.form == Type::MutableReference && arg.type.element &&
            is_pin_kind_unsafe_for_move(
                classify_type(program, fixed, *arg.type.element, &fn))) {
          if (emit_diags) {
            const std::string param_name =
                callee && i < callee->parameters.size()
                    ? callee->parameters[i].name
                    : std::to_string(i);
            emit(diagnostic_rules::pin_non_pin_mut, arg.span,
                 "cannot pass pinned '&mut " + arg.type.element->name.str() +
                     "' to non-pin parameter '" + param_name +
                     "'; callee could replace or swap the value",
                 "pin.non-pin-mut",
                 "Non-pin '&mut' parameters allow swapping or replacing the "
                 "referent.",
                 arg.text);
          }
        }
      };

      if (e.operands_first && n > 1) {
        for (size_t i = 1; i < n; ++i) {
          eval_arg(i);
        }
        eval_arg(0);
      } else {
        for (size_t i = 0; i < n; ++i) {
          eval_arg(i);
        }
      }

      // P3: propagate pin-ref status through `from` returned `&mut R` (never
      // promote opaque call returns like `list.get_mut` / `cell.get_mut` to
      // `ref_origins` past P1).
      const Type* ret_mut = &e.type;
      if ((ret_mut->form == Type::Optional ||
           ret_mut->form == Type::Result) &&
          ret_mut->element) {
        ret_mut = ret_mut->element.get();
      }
      if (ret_mut->form == Type::MutableReference && ret_mut->element &&
          is_pin_kind_unsafe_for_move(
              classify_type(program, fixed, *ret_mut->element, &fn))) {
        auto src_pinned = [&](size_t idx) {
          return idx < arg_vals.size() && arg_vals[idx].is_pin_ref;
        };
        auto src_must_pinned = [&](size_t idx) {
          return idx < arg_vals.size() && arg_vals[idx].must_pin_ref;
        };
        bool any_pin = e.borrow_source && src_pinned(*e.borrow_source);
        if (!any_pin && e.borrow_sources_more) {
          any_pin = std::ranges::any_of(*e.borrow_sources_more, src_pinned);
        }
        bool must_pin = e.borrow_source && src_must_pinned(*e.borrow_source);
        if (must_pin && e.borrow_sources_more) {
          must_pin =
              std::ranges::all_of(*e.borrow_sources_more, src_must_pinned);
        }
        return {any_pin, any_pin && must_pin, {}};
      }
      return {};
    }
    case Expr::Name: {
      if (e.symbol < 0) {
        return {};
      }
      const bool is_pin = state.pin_refs.contains(e.symbol);
      const bool must_pin = state.must_pin_refs.contains(e.symbol);
      const auto orig_it = state.ref_origins.find(e.symbol);
      return {is_pin, must_pin,
              orig_it != state.ref_origins.end()
                  ? orig_it->second
                  : std::vector<TrackedPlace>{}};
    }
    case Expr::Initializer:
    case Expr::Variant:
    case Expr::ArrayLiteral:
    case Expr::ArrayRepeat: {
      for (const auto& a : e.args) {
        if (a && eval_expr(*a, state, emit_diags)) {
          // P4: pin-ref cannot be stored inside struct/enum/tuple/array
          // literal.
          if (emit_diags) {
            emit(diagnostic_rules::pin_store_ref, a->span,
                 "cannot store a pinned reference inside a struct, enum, "
                 "closure, or "
                 "generic value argument",
                 "pin.store-ref",
                 "Pinned references are scoped to flow-tracked bindings and "
                 "calls.",
                 a->text);
          }
        }
      }
      return {};
    }
    case Expr::New: {
      // Check closure captures: closures lifting &mut pin-ref violate P4;
      // `[move p]` on pinned `p` violates base no-move.
      for (const auto& a : e.args) {
        if (a && eval_expr(*a, state, emit_diags)) {
          if (emit_diags) {
            emit(diagnostic_rules::pin_store_ref, a->span,
                 "cannot store a pinned reference inside a struct, enum, "
                 "closure, or "
                 "generic value argument",
                 "pin.store-ref",
                 "Closures cannot capture pinned '&mut' references.",
                 a->text);
          }
        }
      }
      return {};
    }
    case Expr::Match: {
      bool scrutinee_pin = false;
      bool scrutinee_must_pin = false;
      std::vector<TrackedPlace> scrutinee_places;
      if (!e.args.empty() && e.args[0]) {
        const ExprValue scrut_val =
            eval_expr_ext(*e.args[0], state, emit_diags);
        resolve_match_scrutinee(*e.args[0], state, scrut_val, scrutinee_pin,
                                scrutinee_must_pin, scrutinee_places);
      }
      FlowState joined = state;
      bool have_arm = false;
      for (const auto& arm : e.arms) {
        if (!arm) {
          continue;
        }
        FlowState arm_state = state;
        bind_arm_patterns(*arm, scrutinee_pin, scrutinee_must_pin,
                          scrutinee_places, arm_state);
        if (arm->guard) {
          eval_expr_ext(*arm->guard, arm_state, emit_diags);
        }
        if (arm->expr) {
          eval_expr_ext(*arm->expr, arm_state, emit_diags);
        }
        if (arm->body) {
          walk_stmt(*arm->body, arm_state, emit_diags);
        }
        if (!have_arm) {
          joined = std::move(arm_state);
          have_arm = true;
        } else {
          joined.join_from(arm_state);
        }
      }
      state = std::move(joined);
      return {};
    }
    default:
      for (const auto& a : e.args) {
        if (a) {
          eval_expr_ext(*a, state, emit_diags);
        }
      }
      return {};
  }
}

void FunctionPinChecker::resolve_match_scrutinee(const Expr& scrutinee, const FlowState& state,
                             const ExprValue& scrut_val, bool& scrut_pin,
                             bool& scrut_must_pin,
                             std::vector<TrackedPlace>& scrut_places) const {
  scrut_pin = scrut_val.is_pin_ref;
  scrut_must_pin = scrut_val.must_pin_ref;
  const Expr* target = (scrutinee.kind == Expr::Borrow &&
                        !scrutinee.args.empty() && scrutinee.args[0])
                           ? scrutinee.args[0].get()
                           : &scrutinee;
  TrackedPlace scrut_place;
  const bool has_scrut =
      extract_tracked_place(*target, state, scrut_place, true);
  if (has_scrut && target->type.form != Type::MutableReference) {
    scrut_places.push_back(scrut_place);
  } else if (!scrut_val.ref_origins.empty()) {
    scrut_places = scrut_val.ref_origins;
  }
  if (!scrut_places.empty()) {
    if (std::ranges::any_of(scrut_places, [&](const TrackedPlace& p) {
          return state.find_overlap(p) != nullptr;
        })) {
      scrut_pin = true;
    }
    if (std::ranges::all_of(scrut_places, [&](const TrackedPlace& p) {
          return state.find_overlap(p) != nullptr;
        })) {
      scrut_must_pin = true;
    }
  }
}

void FunctionPinChecker::apply_if_let_binding(const Stmt& st, bool scrutinee_pin,
                          bool scrutinee_must_pin,
                          const std::vector<TrackedPlace>& scrutinee_places,
                          FlowState& state) {
  if (st.symbol < 0) {
    return;
  }
  symbol_types[st.symbol] = st.type;
  symbol_names[st.symbol] = st.name.Str();
  if (st.type.form == Type::MutableReference && st.type.element &&
      is_pin_kind_unsafe_for_move(
          classify_type(program, fixed, *st.type.element, &fn))) {
    if (scrutinee_pin) {
      state.pin_refs.try_emplace(st.symbol, PinRefInfo{st.span});
    }
    if (scrutinee_must_pin) {
      state.must_pin_refs.insert(st.symbol);
    }
    if (!scrutinee_places.empty()) {
      state.set_origins(st.symbol, scrutinee_places);
    }
  }
}

void FunctionPinChecker::bind_arm_patterns(const MatchArm& arm, bool scrutinee_pin,
                       bool scrutinee_must_pin,
                       const std::vector<TrackedPlace>& scrutinee_places,
                       FlowState& arm_state) {
  const size_t n = std::min(arm.symbols.size(), arm.types.size());
  for (size_t i = 0; i < n; ++i) {
    const int sym = arm.symbols[i];
    if (sym < 0) {
      continue;
    }
    symbol_types[sym] = arm.types[i];
    if (i < arm.bindings.size()) {
      symbol_names[sym] = arm.bindings[i];
    }
    if (arm.types[i].form == Type::MutableReference && arm.types[i].element &&
        is_pin_kind_unsafe_for_move(
            classify_type(program, fixed, *arm.types[i].element, &fn))) {
      if (scrutinee_pin) {
        arm_state.pin_refs.try_emplace(sym, PinRefInfo{arm.span});
      }
      if (scrutinee_must_pin) {
        arm_state.must_pin_refs.insert(sym);
      }
      if (!scrutinee_places.empty()) {
        arm_state.set_origins(sym, scrutinee_places);
      }
    }
  }
}

void FunctionPinChecker::walk_stmt(const Stmt& st, FlowState& state, bool emit_diags) {
  const bool prev_unsafe = in_unsafe_block;
  if (st.kind == Stmt::Block && st.unsafe_block) {
    in_unsafe_block = true;
  }
  switch (st.kind) {
    case Stmt::Block:
      for (const auto& sub : st.statements) {
        if (sub) {
          walk_stmt(*sub, state, emit_diags);
        }
      }
      break;
    case Stmt::Binding:
      if (st.symbol >= 0) {
        symbol_types[st.symbol] = st.type;
        symbol_names[st.symbol] = st.name.Str();
      }
      if (st.expr) {
        const ExprValue init_val = eval_expr_ext(*st.expr, state, emit_diags);
        if (st.symbol >= 0 && st.type.form == Type::MutableReference) {
          if (init_val.is_pin_ref) {
            state.pin_refs.try_emplace(st.symbol, PinRefInfo{st.span});
          }
          if (init_val.must_pin_ref) {
            state.must_pin_refs.insert(st.symbol);
          }
          if (!init_val.ref_origins.empty()) {
            state.set_origins(st.symbol, init_val.ref_origins);
          }
        }
      }
      break;
    case Stmt::Assign: {
      auto finish_assign = [&](bool has_lhs, const TrackedPlace& lhs,
                               const ExprValue& rhs_val) {
        const bool local_mut_ref =
            st.place && st.place->kind == Expr::Name &&
            st.place->symbol >= 0 &&
            st.place->type.form == Type::MutableReference;
        if (local_mut_ref) {
          const int sym = st.place->symbol;
          if (rhs_val.is_pin_ref) {
            state.pin_refs.insert_or_assign(sym, PinRefInfo{st.span});
          } else {
            state.pin_refs.erase(sym);
          }
          if (rhs_val.must_pin_ref) {
            state.must_pin_refs.insert(sym);
          } else {
            state.must_pin_refs.erase(sym);
          }
          state.set_origins(sym, rhs_val.ref_origins);
        } else if (rhs_val.is_pin_ref && emit_diags) {
          emit(diagnostic_rules::pin_store_ref,
               st.expr ? st.expr->span : st.span,
               "cannot store a pinned reference inside a struct, enum, "
               "closure, or "
               "generic value argument",
               "pin.store-ref",
               "Pinned references are scoped to flow-tracked bindings and "
               "calls.",
               st.expr ? st.expr->text
                       : (st.place ? st.place->text : st.name.Str()));
        }
        if (has_lhs) {
          // Overwriting `p = expr` drops old `p` in place before writing
          // `expr`, clearing pin!
          state.clear_place(lhs);
        }
      };
      if (st.value_first) {
        const ExprValue rhs_val =
            st.expr ? eval_expr_ext(*st.expr, state, emit_diags)
                    : ExprValue{};
        TrackedPlace lhs;
        const bool has_lhs =
            st.place && extract_tracked_place(*st.place, state, lhs, true);
        if (!has_lhs && st.place) {
          eval_expr_ext(*st.place, state, emit_diags);
        }
        finish_assign(has_lhs, lhs, rhs_val);
      } else {
        TrackedPlace lhs;
        const bool has_lhs =
            st.place && extract_tracked_place(*st.place, state, lhs, true);
        if (!has_lhs && st.place) {
          eval_expr_ext(*st.place, state, emit_diags);
        }
        const ExprValue rhs_val =
            st.expr ? eval_expr_ext(*st.expr, state, emit_diags)
                    : ExprValue{};
        finish_assign(has_lhs, lhs, rhs_val);
      }
      break;
    }
    case Stmt::Expression:
    case Stmt::Discard:
    case Stmt::Return:
      if (st.expr) {
        eval_expr(*st.expr, state, emit_diags);
      }
      break;
    default:
      if (st.condition) {
        eval_expr(*st.condition, state, emit_diags);
      }
      if (st.expr) {
        eval_expr(*st.expr, state, emit_diags);
      }
      break;
  }
  in_unsafe_block = prev_unsafe;
}

void FunctionPinChecker::run_block(const borrow_cfg::Forward& cfg,
               const borrow_cfg::ForwardBlock& blk, FlowState& state,
               bool emit_diags) {
  const bool prev_unsafe = in_unsafe_block;
  if (blk.stmt && blk.stmt->kind == Stmt::Block && blk.stmt->unsafe_block) {
    in_unsafe_block = true;
  }
  for (const auto& step :
       cfg.block_steps(static_cast<uint32_t>(&blk - cfg.blocks.data()))) {
    switch (step.kind) {
      case borrow_cfg::Step::Simple:
        if (step.stmt) {
          const bool prev_u = in_unsafe_block;
          in_unsafe_block = state.unsafe_depth > 0;
          walk_stmt(*step.stmt, state, emit_diags);
          in_unsafe_block = prev_u;
        }
        break;
      case borrow_cfg::Step::Enter:
        if (step.stmt) {
          if (step.stmt->kind == Stmt::Block && step.stmt->unsafe_block) {
            ++state.unsafe_depth;
          }
          in_unsafe_block = state.unsafe_depth > 0;
          const Expr* scrutinee = nullptr;
          if (step.stmt->kind == Stmt::Match && step.stmt->expr &&
              step.stmt->expr->kind == Expr::Match &&
              !step.stmt->expr->args.empty()) {
            scrutinee = step.stmt->expr->args[0].get();
          } else if (step.stmt->condition) {
            scrutinee = step.stmt->condition.get();
          } else {
            scrutinee = step.stmt->expr.get();
          }
          if (scrutinee) {
            const ExprValue scrut_val =
                eval_expr_ext(*scrutinee, state, emit_diags);
            if (step.stmt->kind == Stmt::Match ||
                step.stmt->kind == Stmt::IfLet) {
              bool scrut_pin = false;
              bool scrut_must_pin = false;
              std::vector<TrackedPlace> scrut_places;
              resolve_match_scrutinee(*scrutinee, state, scrut_val, scrut_pin,
                                      scrut_must_pin, scrut_places);
              last_match_scrutinee_pin = scrut_pin;
              last_match_scrutinee_must_pin = scrut_must_pin;
              last_match_scrutinee_places = std::move(scrut_places);
            }
          }
        }
        break;
      case borrow_cfg::Step::ArmGuard:
        if (step.arm) {
          in_unsafe_block = state.unsafe_depth > 0;
          bind_arm_patterns(*step.arm, last_match_scrutinee_pin,
                            last_match_scrutinee_must_pin,
                            last_match_scrutinee_places, state);
          if (step.arm->guard) {
            eval_expr(*step.arm->guard, state, emit_diags);
          }
        }
        break;
      case borrow_cfg::Step::ArmExpr:
        if (step.arm) {
          in_unsafe_block = state.unsafe_depth > 0;
          bind_arm_patterns(*step.arm, last_match_scrutinee_pin,
                            last_match_scrutinee_must_pin,
                            last_match_scrutinee_places, state);
          if (step.arm->expr) {
            eval_expr(*step.arm->expr, state, emit_diags);
          }
        }
        break;
      case borrow_cfg::Step::Close:
        if (step.scope < cfg.scope_counts.size()) {
          const auto syms = cfg.scope_symbols(step.scope);
          const size_t limit =
              std::min(static_cast<size_t>(step.count), syms.size());
          for (size_t i = 0; i < limit; ++i) {
            state.erase_symbol(syms[i]);
          }
        }
        break;
      case borrow_cfg::Step::Return:
      case borrow_cfg::Step::ReturnEval:
        if (step.stmt && step.stmt->expr) {
          in_unsafe_block = state.unsafe_depth > 0;
          eval_expr(*step.stmt->expr, state, emit_diags);
        }
        break;
      case borrow_cfg::Step::Prune:
        if (step.stmt && step.stmt->kind == Stmt::Block &&
            step.stmt->unsafe_block && state.unsafe_depth > 0) {
          --state.unsafe_depth;
        }
        in_unsafe_block = state.unsafe_depth > 0;
        break;
      case borrow_cfg::Step::ReturnFinish:
      case borrow_cfg::Step::ClearHeld:
      case borrow_cfg::Step::End:
        break;
    }
  }
  in_unsafe_block = prev_unsafe;
}

}  // namespace Agni::pinning::detail
