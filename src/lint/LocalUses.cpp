#include "lint/LocalUses.hpp"

#include <algorithm>

#include "lint/SourceIndex.hpp"
#include "model/Ast.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

void collect_used_symbols_stmt(const Stmt* st, LocalUses& used) {
  if (!st) {
    return;
  }
  if (used.track_mutations && st->kind == Stmt::Assign && st->place &&
      st->place->kind == Expr::Name && st->place->symbol >= 0) {
    used.symbols[st->place->symbol].needs_mutability = true;
  }
  collect_used_symbols_expr(st->expr.get(), used);
  collect_used_symbols_expr(st->condition.get(), used);
  collect_used_symbols_expr(st->place.get(), used);
  collect_used_symbols_stmt(st->init.get(), used);
  collect_used_symbols_stmt(st->increment.get(), used);
  collect_used_symbols_stmt(st->body.get(), used);
  collect_used_symbols_stmt(st->otherwise.get(), used);
  for (const auto& s : st->statements) {
    collect_used_symbols_stmt(s.get(), used);
  }
}

void collect_used_symbols_expr(const Expr* e, LocalUses& used) {
  if (!e) {
    return;
  }
  if (e->kind == Expr::Name && e->symbol >= 0) {
    auto& last = used.symbols[e->symbol].last;
    last = std::max(last, e->span.m_End);
  }
  if (used.track_mutations &&
      (e->kind == Expr::Borrow || e->kind == Expr::RawAddress ||
       e->kind == Expr::MethodCall) &&
      !e->args.empty()) {
    const auto& place = *e->args.front();
    if (place.kind == Expr::Name && place.symbol >= 0) {
      used.symbols[place.symbol].needs_mutability = true;
    }
  }
  if (e->count) {
    collect_used_symbols_expr(e->count.get(), used);
  }
  for (const auto& a : e->args) {
    collect_used_symbols_expr(a.get(), used);
  }
  for (const auto& arm : e->arms) {
    collect_used_symbols_expr(arm->guard.get(), used);
    collect_used_symbols_expr(arm->expr.get(), used);
    collect_used_symbols_stmt(arm->body.get(), used);
  }
}

bool condition_gated_block(const Source& source, const Stmt& st) {
  return st.kind == Stmt::Block && st.span.m_Start < source.m_Text.size() &&
         source.m_Text[st.span.m_Start] == '@';
}

bool stmt_terminates(const Source& source, const Stmt& st) {
  switch (st.kind) {
    case Stmt::Return:
    case Stmt::Break:
    case Stmt::Continue:
      return true;
    case Stmt::Block:
      if (st.range_for || st.for_in || condition_gated_block(source, st)) {
        return false;
      }
      return std::ranges::any_of(st.statements, [&](const S& inner) {
        return inner && stmt_terminates(source, *inner);
      });
    case Stmt::If:
      return st.body && st.otherwise && stmt_terminates(source, *st.body) &&
             stmt_terminates(source, *st.otherwise);
    case Stmt::Expression:
    case Stmt::Discard:
    case Stmt::Binding:
    case Stmt::Assign:
    case Stmt::Match:
      return st.expr && st.expr->terminates;
    default:
      return false;
  }
}

void add_pattern_binding_spans(const Source& source, const MatchArm& arm,
                               std::string_view name, Span& out_span) {
  // Pattern bindings lie between `arm.span.start` and `=>` inside `arm.span`.
  Span search = arm.span;
  if (search.m_End <= source.m_Text.size() && search.m_Start < search.m_End) {
    const std::string_view text = source.m_Text;
    const size_t arrow = text.find("=>", search.m_Start);
    if (arrow != std::string_view::npos && arrow < search.m_End) {
      search.m_End = arrow;
    }
  }
  out_span = find_ident_span(source, search, name);
}

bool literal_bound(const Expr& e) {
  if (e.kind == Expr::Unary && e.text == "-" && e.args.size() == 1) {
    return literal_bound(*e.args[0]);
  }
  return e.kind == Expr::Integer && e.literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else
// nullptr.
const Expr* root_name(const Expr* e) {
  while (e) {
    if (e->kind == Expr::Name) {
      return e;
    }
    if ((e->kind == Expr::Member || e->kind == Expr::Dereference ||
         e->kind == Expr::Borrow || e->kind == Expr::Index ||
         e->kind == Expr::Length || e->kind == Expr::PlaceValue) &&
        !e->args.empty()) {
      e = e->args[0].get();
      continue;
    }
    return nullptr;
  }
  return nullptr;
}

// The local a non-literal simple bound reads (`n`, `s.n`, `xs.len()`,
// `b.len()`), else nullptr. A len call is rooted at its first argument, not at
// the call itself.
const Expr* bound_root(const Expr& e) {
  if (e.kind == Expr::Name || e.kind == Expr::Member) {
    return root_name(&e);
  }
  const bool len =
      e.kind == Expr::Length ||
      ((e.kind == Expr::Call || e.kind == Expr::MethodCall) &&
       (e.text == "len" || e.text.ends_with(".len")) && e.args.size() == 1);
  return len && !e.args.empty() ? root_name(e.args[0].get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a
// local / field read, or a `len()` of one. Returns the root local name ("" for
// a literal), nullopt otherwise.
std::optional<std::string> simple_bound(const Expr& e) {
  if (literal_bound(e)) {
    return std::string{};
  }
  const auto* root = bound_root(e);
  return root ? std::optional<std::string>{root->text} : std::nullopt;
}

void Touched::add(const Expr* place) {
  if (const auto* root = root_name(place)) {
    names.push_back(root->text);
  }
}

bool Touched::has(std::string_view name) const {
  for (const auto& n : names) {
    if (n == name) {
      return true;
    }
  }
  return false;
}

void Touched::expr(const Expr* e) {
  if (!e) {
    return;
  }
  if (e->kind == Expr::Call || e->kind == Expr::MethodCall) {
    calls = true;
  }
  if ((e->kind == Expr::Borrow && e->text.starts_with("&mut")) ||
      (e->kind == Expr::RawAddress && e->text == "&raw mut") ||
      (e->kind == Expr::MethodCall && !e->args.empty())) {
    add(e->args[0].get());
  }
  for (const auto& a : e->args) {
    expr(a.get());
  }
  for (const auto& arm : e->arms) {
    expr(arm->guard.get());
    expr(arm->expr.get());
    stmt(arm->body.get());
  }
}

void Touched::stmt(const Stmt* st) {
  if (!st) {
    return;
  }
  if (st->kind == Stmt::Assign) {
    add(st->place.get());
  }
  expr(st->expr.get());
  expr(st->condition.get());
  expr(st->place.get());
  for (const auto& s : st->statements) {
    stmt(s.get());
  }
  stmt(st->body.get());
  stmt(st->otherwise.get());
  stmt(st->init.get());
  stmt(st->increment.get());
}

std::vector<Span> merge_inactive_spans(const std::vector<Span>& spans) {
  std::vector<Span> out;
  out.reserve(spans.size());
  for (const Span s : spans) {
    if (s.m_Start < s.m_End) {
      out.push_back(s);
    }
  }
  std::ranges::sort(out, [](Span a, Span b) { return a.m_Start < b.m_Start; });
  size_t write = 0;
  for (const Span s : out) {
    if (write == 0 || s.m_Start > out[write - 1].m_End) {
      out[write++] = s;
    } else if (s.m_End > out[write - 1].m_End) {
      out[write - 1].m_End = s.m_End;
    }
  }
  out.resize(write);
  return out;
}

}  // namespace Agni
