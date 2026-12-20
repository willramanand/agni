#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

struct Expr;
struct MatchArm;
struct Source;
struct Stmt;

struct LocalUse {
  size_t last = 0;
  bool needs_mutability = false;
};

struct LocalUses {
  std::unordered_map<int, LocalUse> symbols;
  bool track_mutations = false;

  bool contains(int symbol) const { return symbols.contains(symbol); }
  const LocalUse* lookup(int symbol) const {
    const auto it = symbols.find(symbol);
    return it == symbols.end() ? nullptr : &it->second;
  }
};

void collect_used_symbols_expr(const Expr* e, LocalUses& used);
void collect_used_symbols_stmt(const Stmt* st, LocalUses& used);

// A block under `@target::..` / `@build::..` conditions: the parser starts its
// span at the `@`. Target selection keeps an active one as a plain Block, so
// the source is the only mark.
bool condition_gated_block(const Source& source, const Stmt& st);

// Whether `st` diverges on every target: a gated block's `return` holds on this
// target only, so the code after it still runs on the others (no W0926 there).
bool stmt_terminates(const Source& source, const Stmt& st);

void add_pattern_binding_spans(const Source& source, const MatchArm& arm,
                               std::string_view name, Span& out_span);

bool literal_bound(const Expr& e);
const Expr* root_name(const Expr* e);
const Expr* bound_root(const Expr& e);
std::optional<std::string> simple_bound(const Expr& e);

// Locals the body may change: assigned places, `&mut` borrows, method
// receivers.
struct Touched {
  std::vector<std::string> names;
  bool calls = false;  // any call: an aliased bound (`&mut`, pointer) may
                       // change through it

  void add(const Expr* place);
  bool has(std::string_view name) const;
  void expr(const Expr* e);
  void stmt(const Stmt* st);
};

std::vector<Span> merge_inactive_spans(const std::vector<Span>& spans);

}  // namespace Agni
