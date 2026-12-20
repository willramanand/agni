#include "borrow/Cfg.hpp"
#include "borrow/CfgInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Type.hpp"

namespace Agni::borrow_cfg {
// A generic body is checked once for every instance: a type parameter (not
// `Copy`) or a generic struct / enum over one may need cleanup in some instance
// (`Box<own Item>`), while `needs_cleanup` is false for it here. References
// never need cleanup.
bool may_need_cleanup(const Type& t) {
  if (t.needs_cleanup()) {
    return true;
  }
  switch (t.form) {
    case Type::Parameter:
      return !(t.traits && t.traits->copyable);
    case Type::Named:
      return t.traits && t.traits->parametric;
    case Type::Optional:
    case Type::Array:
      return t.element && may_need_cleanup(*t.element);
    case Type::Result:
      return (t.element && may_need_cleanup(*t.element)) ||
             (t.error && may_need_cleanup(*t.error));
    default:
      return false;
  }
}

int chain_root(const Expr& e) {
  const Expr* at = &e;
  while ((at->kind == Expr::Member || at->kind == Expr::Index ||
          at->kind == Expr::Dereference) &&
         !at->args.empty() && at->args[0]) {
    at = at->args[0].get();
  }
  return at->kind == Expr::Name && at->link_name.Empty() ? at->symbol : -1;
}

namespace {
// Adds to `out` the locals a value of `e` may refer to: the borrow-carrying
// roots of its `&` operands and the referents of every local it reads.
void referent_roots(const Expr& e, const std::vector<std::vector<int>>& referents, std::vector<int>& out) {
  const auto add = [&out](int symbol) {
    if (std::find(out.begin(), out.end(), symbol) == out.end()) {
      out.push_back(symbol);
    }
  };
  // A view of a place (`xs[a..b]`, `&xs[..]`, the `for (x in xs)` view)
  // borrows its base like `&xs` does: without it, reads through the view
  // never kept xs's loans live.
  if ((e.kind == Expr::Borrow || e.kind == Expr::Subslice) &&
      !e.args.empty() && e.args[0]) {
    const Expr* root = e.args[0].get();
    while ((root->kind == Expr::Member || root->kind == Expr::Index ||
            root->kind == Expr::Subslice) &&
           !root->args.empty() && root->args[0]) {
      root = root->args[0].get();
    }
    if (root->kind == Expr::Name && root->link_name.Empty() &&
        root->symbol >= 0 && root->type.contains_borrow()) {
      add(root->symbol);
    }
  }
  if (e.kind == Expr::Name && e.link_name.Empty() && e.symbol >= 0 &&
      static_cast<size_t>(e.symbol) < referents.size()) {
    for (const int symbol : referents[static_cast<size_t>(e.symbol)]) {
      add(symbol);
    }
  }
  if (e.kind == Expr::Integer) {
    return;
  }
  for (const auto& arg : e.args) {
    if (arg) {
      referent_roots(*arg, referents, out);
    }
  }
  for (const auto& arm : e.arms) {
    if (arm && arm->expr) {
      referent_roots(*arm->expr, referents, out);
    }
  }
}
// The (target, value) pairs of borrow-carrying bindings and assignments to a
// local, in `st`.
void arm_sources(Expr& e, std::vector<std::pair<int, const Expr*>>& out);
void referent_sources(Stmt& st,
                             std::vector<std::pair<int, const Expr*>>& out) {
  if (st.kind == Stmt::Binding && st.symbol >= 0 && st.expr &&
      st.type.contains_borrow()) {
    out.emplace_back(st.symbol, st.expr.get());
  } else if (st.kind == Stmt::Assign && st.place &&
             st.place->kind == Expr::Name && st.place->symbol >= 0 &&
             st.expr && st.place->type.contains_borrow()) {
    out.emplace_back(st.place->symbol, st.expr.get());
  }
  for (auto& inner : st.statements) {
    referent_sources(*inner, out);
  }
  for (Stmt* child : {st.body.get(), st.otherwise.get(), st.init.get(),
                      st.increment.get()}) {
    if (child) {
      referent_sources(*child, out);
    }
  }
  // Arm bodies of every `match` in the statement's expressions (RF2.d.2,
  // D1068: a value match's leaving block arm may bind or assign a local too).
  for (Expr* e : {st.expr.get(), st.condition.get(), st.place.get()}) {
    if (e) {
      arm_sources(*e, out);
    }
  }
}
void arm_sources(Expr& e,
                        std::vector<std::pair<int, const Expr*>>& out) {
  for (auto& arg : e.args) {
    if (arg) {
      arm_sources(*arg, out);
    }
  }
  for (auto& arm : e.arms) {
    if (!arm) {
      continue;
    }
    if (arm->body) {
      referent_sources(*arm->body, out);
    }
    if (arm->guard) {
      arm_sources(*arm->guard, out);
    }
    if (arm->expr) {
      arm_sources(*arm->expr, out);
    }
  }
}
}  // namespace

std::vector<std::vector<int>> collect_referents(Stmt& body, Graph& graph) {
  std::vector<std::vector<int>> referents;
  std::vector<std::pair<int, const Expr*>> sources;
  referent_sources(body, sources);
  bool changed = !sources.empty();
  while (changed) {  // a fixpoint: a loop body may copy rr before its later
                     // `rr = &r`
    changed = false;
    for (const auto& [target, value] : sources) {
      std::vector<int> found;
      referent_roots(*value, referents, found);
      if (referents.size() <= static_cast<size_t>(target)) {
        referents.resize(static_cast<size_t>(target) + 1);
      }
      auto& slot = referents[static_cast<size_t>(target)];
      for (const int symbol : found) {
        if (symbol != target &&
            std::find(slot.begin(), slot.end(), symbol) == slot.end()) {
          slot.push_back(symbol);
          changed = true;
        }
      }
    }
  }
  const size_t ref_count = referents.size();
  graph.referent_offsets.resize(ref_count);
  graph.referent_counts.resize(ref_count);
  uint32_t total_refs = 0;
  for (size_t i = 0; i < ref_count; ++i) {
    graph.referent_offsets[i] = total_refs;
    const auto sz = static_cast<uint32_t>(referents[i].size());
    graph.referent_counts[i] = sz;
    total_refs += sz;
  }
  graph.referent_data.reserve(total_refs);
  for (const auto& row : referents) {
    graph.referent_data.insert(graph.referent_data.end(), row.begin(),
                               row.end());
  }
  return referents;
}

std::vector<uint32_t> forward_rank(const Forward& graph) {
  const auto count = static_cast<uint32_t>(graph.blocks.size());
  std::vector<uint32_t> order;
  std::vector<bool> seen(count, false);
  std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
  seen[0] = true;
  while (!stack.empty()) {
    auto& [at, child] = stack.back();
    const auto successors = graph.block_successors(at);
    if (child < successors.size()) {
      const uint32_t to = successors[successors.size() - 1 - child++];
      if (!seen[to]) {
        seen[to] = true;
        stack.emplace_back(to, 0);
      }
      continue;
    }
    order.push_back(at);
    stack.pop_back();
  }
  std::vector<uint32_t> rank(count, UINT32_MAX);
  for (size_t i = 0; i < order.size(); ++i) {
    rank[order[i]] = static_cast<uint32_t>(order.size() - 1 - i);
  }
  return rank;
}

}  // namespace Agni::borrow_cfg
