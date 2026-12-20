#include "sema/incremental/body_compatibility.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni {

namespace {
bool StmtHasConstFor(const Stmt& st);

bool ExprHasConstFor(const Expr& ex) {
  for (const auto& a : ex.args) {
    if (a && ExprHasConstFor(*a)) {
      return true;
    }
  }
  for (const auto& arm : ex.arms) {
    if (!arm) {
      continue;
    }
    if (arm->guard && ExprHasConstFor(*arm->guard)) {
      return true;
    }
    if (arm->expr && ExprHasConstFor(*arm->expr)) {
      return true;
    }
    if (arm->body && StmtHasConstFor(*arm->body)) {
      return true;
    }
  }
  return false;
}

bool StmtHasConstFor(const Stmt& st) {
  if (st.kind == Stmt::ConstFor) {
    return true;
  }
  for (const E* ex : {&st.expr, &st.condition, &st.place}) {
    if (*ex && ExprHasConstFor(**ex)) {
      return true;
    }
  }
  for (const auto& child : st.statements) {
    if (child && StmtHasConstFor(*child)) {
      return true;
    }
  }
  for (const S* child : {&st.body, &st.otherwise, &st.init, &st.increment}) {
    if (*child && StmtHasConstFor(**child)) {
      return true;
    }
  }
  return false;
}

bool SameTokensOutsideBodies(const Source& old_src,
                             const std::vector<Token>& old_tokens,
                             const std::vector<Span>& old_bodies,
                             const Source& new_src,
                             const std::vector<Token>& new_tokens,
                             const std::vector<Span>& new_bodies) {
  if (old_bodies.size() != new_bodies.size()) {
    return false;
  }
  auto check_intervals = [](const std::vector<Span>& spans, size_t limit) {
    size_t prev_end = 0;
    for (const auto& sp : spans) {
      if (sp.m_Start >= sp.m_End || sp.m_End > limit || sp.m_Start < prev_end) {
        return false;
      }
      prev_end = sp.m_End;
    }
    return true;
  };
  if (!check_intervals(old_bodies, old_src.m_Text.size()) ||
      !check_intervals(new_bodies, new_src.m_Text.size())) {
    return false;
  }
  // Extract non-body token indices with sentinel (-1 - body_idx) where each
  // body sat.
  auto extract = [](const std::vector<Token>& toks,
                    const std::vector<Span>& bodies,
                    std::vector<int64_t>& seq) -> bool {
    seq.clear();
    seq.reserve(toks.size());
    size_t bi = 0;
    bool in_body = false;
    bool saw_open = false;
    bool saw_close = false;
    for (size_t ti = 0; ti < toks.size(); ++ti) {
      const auto& t = toks[ti];
      if (t.kind == Token::kEnd) {
        if (in_body) {
          return false;
        }
        seq.push_back(static_cast<int64_t>(ti));
        continue;
      }
      if (bi < bodies.size() && t.span.m_Start >= bodies[bi].m_Start &&
          t.span.m_End <= bodies[bi].m_End) {
        if (!in_body) {
          if (t.span.m_Start != bodies[bi].m_Start || t.kind != Token::kSymbol ||
              t.text != "{") {
            return false;
          }
          in_body = true;
          saw_open = true;
          saw_close = false;
          seq.push_back(-1 - static_cast<int64_t>(bi));
        }
        if (t.span.m_End == bodies[bi].m_End) {
          if (t.kind != Token::kSymbol || t.text != "}") {
            return false;
          }
          saw_close = true;
          in_body = false;
          ++bi;
        }
        continue;
      }
      if (in_body) {
        return false;  // token straddled body boundary
      }
      if (bi < bodies.size() && t.span.m_Start >= bodies[bi].m_Start) {
        return false;  // missed or straddled body interval
      }
      seq.push_back(static_cast<int64_t>(ti));
    }
    return !in_body && bi == bodies.size() &&
           (bodies.empty() || (saw_open && saw_close));
  };
  std::vector<int64_t> old_seq, new_seq;
  if (!extract(old_tokens, old_bodies, old_seq) ||
      !extract(new_tokens, new_bodies, new_seq)) {
    return false;
  }
  if (old_seq.size() != new_seq.size()) {
    return false;
  }
  for (size_t i = 0; i < old_seq.size(); ++i) {
    if (old_seq[i] < 0 || new_seq[i] < 0) {
      if (old_seq[i] != new_seq[i]) {
        return false;
      }
      continue;
    }
    const auto& ot = old_tokens[static_cast<size_t>(old_seq[i])];
    const auto& nt = new_tokens[static_cast<size_t>(new_seq[i])];
    if (ot.kind != nt.kind || ot.text != nt.text) {
      return false;
    }
    if (ot.kind == Token::kText || ot.kind == Token::kChar) {
      if (ot.span.m_End > old_src.m_Text.size() ||
          nt.span.m_End > new_src.m_Text.size()) {
        return false;
      }
      const std::string_view os(old_src.m_Text.data() + ot.span.m_Start,
                                ot.span.m_End - ot.span.m_Start);
      const std::string_view ns(new_src.m_Text.data() + nt.span.m_Start,
                                nt.span.m_End - nt.span.m_Start);
      if (os != ns) {
        return false;
      }
    }
  }
  return true;
}

}  // namespace

bool IsBodyOnlyCompatible(const Unit& old_unit, const Source& new_source,
                          const Module& new_mod,
                          const std::vector<Token>& new_tokens,
                          std::vector<size_t>& replaceable_fn_indices) {
  replaceable_fn_indices.clear();
  const auto& old_mod = old_unit.module;
  if (!old_unit.source || old_unit.shipped_std || !old_unit.embedded.empty()) {
    return false;
  }
  if (old_mod.inactive || new_mod.inactive || !old_mod.embeds.empty() ||
      !new_mod.embeds.empty() || !old_mod.condition_blocks.empty() ||
      !new_mod.condition_blocks.empty() || !old_mod.target_conditions.empty() ||
      !new_mod.target_conditions.empty() ||
      old_mod.condition_inputs != new_mod.condition_inputs) {
    return false;
  }
  if (old_mod.name != new_mod.name ||
      old_mod.imports.size() != new_mod.imports.size()) {
    return false;
  }
  for (size_t i = 0; i < old_mod.imports.size(); ++i) {
    const auto& oi = old_mod.imports[i];
    const auto& ni = new_mod.imports[i];
    if (oi.path != ni.path || oi.alias != ni.alias ||
        oi.public_symbol != ni.public_symbol || !oi.target_conditions.empty() ||
        !ni.target_conditions.empty()) {
      return false;
    }
  }
  if (old_mod.functions.size() != new_mod.functions.size() ||
      old_mod.structures.size() != new_mod.structures.size() ||
      old_mod.enumerations.size() != new_mod.enumerations.size() ||
      old_mod.constants.size() != new_mod.constants.size() ||
      old_mod.aliases.size() != new_mod.aliases.size() ||
      old_mod.globals.size() != new_mod.globals.size() ||
      old_mod.interfaces.size() != new_mod.interfaces.size() ||
      old_mod.conformances.size() != new_mod.conformances.size() ||
      old_mod.associated_definitions.size() !=
          new_mod.associated_definitions.size() ||
      old_mod.statement_records.size() != new_mod.statement_records.size() ||
      old_mod.explicit_owner_args.size() !=
          new_mod.explicit_owner_args.size() ||
      old_mod.static_asserts.size() != new_mod.static_asserts.size() ||
      old_mod.std_only.size() != new_mod.std_only.size() ||
      old_mod.pkg_only.size() != new_mod.pkg_only.size()) {
    return false;
  }
  const auto same_span_and_line = [&](Span a, Span b) {
    if (a.m_Start != b.m_Start || a.m_End != b.m_End ||
        a.m_End > old_unit.source->m_Text.size() ||
        b.m_End > new_source.m_Text.size()) {
      return false;
    }
    if (old_unit.source->Locate(a).m_Start != new_source.Locate(b).m_Start) {
      return false;
    }
    const std::string_view os(old_unit.source->m_Text.data() + a.m_Start,
                              a.m_End - a.m_Start);
    const std::string_view ns(new_source.m_Text.data() + b.m_Start,
                              b.m_End - b.m_Start);
    return os == ns;
  };
  // Constants, static globals, and static_asserts keep their checked ASTs from
  // old_unit: require their spans and lines to stay exact against new_source.
  for (size_t i = 0; i < old_mod.constants.size(); ++i) {
    if (!same_span_and_line(old_mod.constants[i].span,
                            new_mod.constants[i].span)) {
      return false;
    }
  }
  for (size_t i = 0; i < old_mod.globals.size(); ++i) {
    if (!same_span_and_line(old_mod.globals[i].span, new_mod.globals[i].span)) {
      return false;
    }
  }
  for (size_t i = 0; i < old_mod.static_asserts.size(); ++i) {
    if (!same_span_and_line(old_mod.static_asserts[i].span,
                            new_mod.static_asserts[i].span)) {
      return false;
    }
  }
  if (!old_mod.synthesized_methods.empty()) {
    for (size_t i = 0; i < old_mod.conformances.size(); ++i) {
      if (!same_span_and_line(old_mod.conformances[i].span,
                              new_mod.conformances[i].span)) {
        return false;
      }
    }
    for (size_t i = 0; i < old_mod.interfaces.size(); ++i) {
      if (!same_span_and_line(old_mod.interfaces[i].span,
                              new_mod.interfaces[i].span)) {
        return false;
      }
    }
  }
  std::vector<std::pair<Span, Span>> body_pairs;
  body_pairs.reserve(old_mod.functions.size());
  for (size_t i = 0; i < old_mod.functions.size(); ++i) {
    const auto& of = old_mod.functions[i];
    const auto& nf = new_mod.functions[i];
    if (of.async_function || nf.async_function || of.closure || nf.closure ||
        of.placeholder || nf.placeholder || of.partial_body ||
        nf.partial_body || of.instance || nf.instance || of.poisoned) {
      return false;
    }
    if (of.name != nf.name || of.parameters.size() != nf.parameters.size() ||
        of.public_symbol != nf.public_symbol || of.const_fn != nf.const_fn ||
        of.c_abi != nf.c_abi || of.unsafe_function != nf.unsafe_function ||
        of.never_result != nf.never_result || of.test != nf.test ||
        of.bench != nf.bench || of.panic_hook != nf.panic_hook ||
        of.inline_hint != nf.inline_hint ||
        of.target_features != nf.target_features || of.builtin != nf.builtin ||
        of.expression_body != nf.expression_body) {
      return false;
    }
    const bool replaceable =
        of.generics.empty() && nf.generics.empty() && of.owner_generics == 0 &&
        !of.const_fn && !of.builtin && of.c_abi != Function::CAbi::Extern &&
        of.body && nf.body && of.body->kind == Stmt::Block &&
        nf.body->kind == Stmt::Block && !of.expression_body &&
        !of.default_body_template && !of.has_default_body &&
        !StmtHasConstFor(*nf.body);
    if (replaceable) {
      const Span old_sp = of.lazy_body.m_End != 0 ? of.lazy_body : of.body->span;
      const Span new_sp = nf.body->span;
      if (old_sp.m_Start >= old_sp.m_End || new_sp.m_Start >= new_sp.m_End) {
        return false;
      }
      replaceable_fn_indices.push_back(i);
      body_pairs.emplace_back(old_sp, new_sp);
    } else {
      // Non-replaceable fn (generic template, const fn, extern C fn, expression
      // body): keeps checked AST from old_unit, so it must NOT have been
      // summary-skipped and its span, line, and exact source substring must
      // stay identical.
      if (of.summary_skipped || of.lazy_body.m_End != 0 ||
          !same_span_and_line(of.span, nf.span)) {
        return false;
      }
    }
  }
  if (replaceable_fn_indices.empty()) {
    return false;
  }
  std::sort(body_pairs.begin(), body_pairs.end(),
            [](const auto& a, const auto& b) {
              return a.first.m_Start < b.first.m_Start;
            });
  std::vector<Span> old_bodies, new_bodies;
  old_bodies.reserve(body_pairs.size());
  new_bodies.reserve(body_pairs.size());
  for (const auto& [os, ns] : body_pairs) {
    old_bodies.push_back(os);
    new_bodies.push_back(ns);
  }
  // Lex old_unit's source into a scratch Source copy so we never touch
  // old_unit.source state.
  Source old_lex_src{old_unit.source->m_Path, old_unit.source->m_Text, {}};
  std::vector<Token> old_tokens;
  if (!TryLex(old_lex_src, old_tokens) || !old_lex_src.m_Diagnostics.empty()) {
    return false;
  }
  return SameTokensOutsideBodies(*old_unit.source, old_tokens, old_bodies,
                                 new_source, new_tokens, new_bodies);
}

}  // namespace Agni
