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
  if (used.track_mutations && st->m_Kind == Stmt::Kind::Assign && st->m_Place &&
      st->m_Place->m_Kind == Expr::Kind::Name && st->m_Place->m_Symbol >= 0) {
    used.symbols[st->m_Place->m_Symbol].needs_mutability = true;
  }
  collect_used_symbols_expr(st->m_Expr.Get(), used);
  collect_used_symbols_expr(st->m_Condition.Get(), used);
  collect_used_symbols_expr(st->m_Place.Get(), used);
  collect_used_symbols_stmt(st->m_Init.Get(), used);
  collect_used_symbols_stmt(st->m_Increment.Get(), used);
  collect_used_symbols_stmt(st->m_Body.Get(), used);
  collect_used_symbols_stmt(st->m_Otherwise.Get(), used);
  for (const auto& s : st->m_Statements) {
    collect_used_symbols_stmt(s.Get(), used);
  }
}

void collect_used_symbols_expr(const Expr* e, LocalUses& used) {
  if (!e) {
    return;
  }
  if (e->m_Kind == Expr::Kind::Name && e->m_Symbol >= 0) {
    auto& last = used.symbols[e->m_Symbol].last;
    last = std::max(last, e->m_Span.m_End);
  }
  if (used.track_mutations &&
      (e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::RawAddress ||
       e->m_Kind == Expr::Kind::MethodCall) &&
      !e->m_Args.empty()) {
    const auto& place = *e->m_Args.front();
    if (place.m_Kind == Expr::Kind::Name && place.m_Symbol >= 0) {
      used.symbols[place.m_Symbol].needs_mutability = true;
    }
  }
  if (e->m_Count) {
    collect_used_symbols_expr(e->m_Count.get(), used);
  }
  for (const auto& a : e->m_Args) {
    collect_used_symbols_expr(a.Get(), used);
  }
  for (const auto& arm : e->m_Arms) {
    collect_used_symbols_expr(arm->m_Guard.Get(), used);
    collect_used_symbols_expr(arm->m_Expr.Get(), used);
    collect_used_symbols_stmt(arm->m_Body.Get(), used);
  }
}

bool condition_gated_block(const Source& source, const Stmt& st) {
  return st.m_Kind == Stmt::Kind::Block && st.m_Span.m_Start < source.m_Text.size() &&
         source.m_Text[st.m_Span.m_Start] == '@';
}

bool stmt_terminates(const Source& source, const Stmt& st) {
  switch (st.m_Kind) {
    case Stmt::Kind::Return:
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
      return true;
    case Stmt::Kind::Block:
      if (st.m_RangeFor || st.m_ForIn || condition_gated_block(source, st)) {
        return false;
      }
      return std::ranges::any_of(st.m_Statements, [&](const S& inner) {
        return inner && stmt_terminates(source, *inner);
      });
    case Stmt::Kind::If:
      return st.m_Body && st.m_Otherwise && stmt_terminates(source, *st.m_Body) &&
             stmt_terminates(source, *st.m_Otherwise);
    case Stmt::Kind::Expression:
    case Stmt::Kind::Discard:
    case Stmt::Kind::Binding:
    case Stmt::Kind::Assign:
    case Stmt::Kind::Match:
      return st.m_Expr && st.m_Expr->m_Terminates;
    default:
      return false;
  }
}

void add_pattern_binding_spans(const Source& source, const MatchArm& arm,
                               std::string_view name, Span& out_span) {
  // Pattern bindings lie between `arm.span.start` and `=>` inside `arm.span`.
  Span search = arm.m_Span;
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
  if (e.m_Kind == Expr::Kind::Unary && e.m_Text == "-" && e.m_Args.size() == 1) {
    return literal_bound(*e.m_Args[0]);
  }
  return e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number;
}

// The local a place expression is rooted at (`xs`, `s.items`, `*p`), else
// nullptr.
const Expr* root_name(const Expr* e) {
  while (e) {
    if (e->m_Kind == Expr::Kind::Name) {
      return e;
    }
    if ((e->m_Kind == Expr::Kind::Member || e->m_Kind == Expr::Kind::Dereference ||
         e->m_Kind == Expr::Kind::Borrow || e->m_Kind == Expr::Kind::Index ||
         e->m_Kind == Expr::Kind::Length || e->m_Kind == Expr::Kind::PlaceValue) &&
        !e->m_Args.empty()) {
      e = e->m_Args[0].Get();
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
  if (e.m_Kind == Expr::Kind::Name || e.m_Kind == Expr::Kind::Member) {
    return root_name(&e);
  }
  const bool len =
      e.m_Kind == Expr::Kind::Length ||
      ((e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) &&
       (e.m_Text == "len" || e.m_Text.ends_with(".len")) && e.m_Args.size() == 1);
  return len && !e.m_Args.empty() ? root_name(e.m_Args[0].Get()) : nullptr;
}

// A bound the range form may evaluate once instead of per test: a literal, a
// local / field read, or a `len()` of one. Returns the root local name ("" for
// a literal), nullopt otherwise.
std::optional<std::string> simple_bound(const Expr& e) {
  if (literal_bound(e)) {
    return std::string{};
  }
  const auto* root = bound_root(e);
  return root ? std::optional<std::string>{root->m_Text} : std::nullopt;
}

void Touched::add(const Expr* place) {
  if (const auto* root = root_name(place)) {
    names.push_back(root->m_Text);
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
  if (e->m_Kind == Expr::Kind::Call || e->m_Kind == Expr::Kind::MethodCall) {
    calls = true;
  }
  if ((e->m_Kind == Expr::Kind::Borrow && e->m_Text.starts_with("&mut")) ||
      (e->m_Kind == Expr::Kind::RawAddress && e->m_Text == "&raw mut") ||
      (e->m_Kind == Expr::Kind::MethodCall && !e->m_Args.empty())) {
    add(e->m_Args[0].Get());
  }
  for (const auto& a : e->m_Args) {
    expr(a.Get());
  }
  for (const auto& arm : e->m_Arms) {
    expr(arm->m_Guard.Get());
    expr(arm->m_Expr.Get());
    stmt(arm->m_Body.Get());
  }
}

void Touched::stmt(const Stmt* st) {
  if (!st) {
    return;
  }
  if (st->m_Kind == Stmt::Kind::Assign) {
    add(st->m_Place.Get());
  }
  expr(st->m_Expr.Get());
  expr(st->m_Condition.Get());
  expr(st->m_Place.Get());
  for (const auto& s : st->m_Statements) {
    stmt(s.Get());
  }
  stmt(st->m_Body.Get());
  stmt(st->m_Otherwise.Get());
  stmt(st->m_Init.Get());
  stmt(st->m_Increment.Get());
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
