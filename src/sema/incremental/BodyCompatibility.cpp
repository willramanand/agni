#include "sema/incremental/BodyCompatibility.hpp"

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
  for (const auto& a : ex.m_Args) {
    if (a && ExprHasConstFor(*a)) {
      return true;
    }
  }
  for (const auto& arm : ex.m_Arms) {
    if (!arm) {
      continue;
    }
    if (arm->m_Guard && ExprHasConstFor(*arm->m_Guard)) {
      return true;
    }
    if (arm->m_Expr && ExprHasConstFor(*arm->m_Expr)) {
      return true;
    }
    if (arm->m_Body && StmtHasConstFor(*arm->m_Body)) {
      return true;
    }
  }
  return false;
}

bool StmtHasConstFor(const Stmt& st) {
  if (st.m_Kind == Stmt::Kind::ConstFor) {
    return true;
  }
  for (const E* ex : {&st.m_Expr, &st.m_Condition, &st.m_Place}) {
    if (*ex && ExprHasConstFor(**ex)) {
      return true;
    }
  }
  for (const auto& child : st.m_Statements) {
    if (child && StmtHasConstFor(*child)) {
      return true;
    }
  }
  for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment}) {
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
      if (t.m_Kind == Token::Kind::End) {
        if (in_body) {
          return false;
        }
        seq.push_back(static_cast<int64_t>(ti));
        continue;
      }
      if (bi < bodies.size() && t.m_Span.m_Start >= bodies[bi].m_Start &&
          t.m_Span.m_End <= bodies[bi].m_End) {
        if (!in_body) {
          if (t.m_Span.m_Start != bodies[bi].m_Start || t.m_Kind != Token::Kind::Symbol ||
              t.m_Text != "{") {
            return false;
          }
          in_body = true;
          saw_open = true;
          saw_close = false;
          seq.push_back(-1 - static_cast<int64_t>(bi));
        }
        if (t.m_Span.m_End == bodies[bi].m_End) {
          if (t.m_Kind != Token::Kind::Symbol || t.m_Text != "}") {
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
      if (bi < bodies.size() && t.m_Span.m_Start >= bodies[bi].m_Start) {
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
    if (ot.m_Kind != nt.m_Kind || ot.m_Text != nt.m_Text) {
      return false;
    }
    if (ot.m_Kind == Token::Kind::Text || ot.m_Kind == Token::Kind::Char) {
      if (ot.m_Span.m_End > old_src.m_Text.size() ||
          nt.m_Span.m_End > new_src.m_Text.size()) {
        return false;
      }
      const std::string_view os(old_src.m_Text.data() + ot.m_Span.m_Start,
                                ot.m_Span.m_End - ot.m_Span.m_Start);
      const std::string_view ns(new_src.m_Text.data() + nt.m_Span.m_Start,
                                nt.m_Span.m_End - nt.m_Span.m_Start);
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
  const auto& old_mod = old_unit.m_Module;
  if (!old_unit.m_Source || old_unit.m_ShippedStd || !old_unit.m_Embedded.empty()) {
    return false;
  }
  if (old_mod.m_Inactive || new_mod.m_Inactive || !old_mod.m_Embeds.empty() ||
      !new_mod.m_Embeds.empty() || !old_mod.m_ConditionBlocks.empty() ||
      !new_mod.m_ConditionBlocks.empty() || !old_mod.m_TargetConditions.empty() ||
      !new_mod.m_TargetConditions.empty() ||
      old_mod.m_ConditionInputs != new_mod.m_ConditionInputs) {
    return false;
  }
  if (old_mod.m_Name != new_mod.m_Name ||
      old_mod.m_Imports.size() != new_mod.m_Imports.size()) {
    return false;
  }
  for (size_t i = 0; i < old_mod.m_Imports.size(); ++i) {
    const auto& oi = old_mod.m_Imports[i];
    const auto& ni = new_mod.m_Imports[i];
    if (oi.m_Path != ni.m_Path || oi.m_Alias != ni.m_Alias ||
        oi.m_PublicSymbol != ni.m_PublicSymbol || !oi.m_TargetConditions.empty() ||
        !ni.m_TargetConditions.empty()) {
      return false;
    }
  }
  if (old_mod.m_Functions.size() != new_mod.m_Functions.size() ||
      old_mod.m_Structures.size() != new_mod.m_Structures.size() ||
      old_mod.m_Enumerations.size() != new_mod.m_Enumerations.size() ||
      old_mod.m_Constants.size() != new_mod.m_Constants.size() ||
      old_mod.m_Aliases.size() != new_mod.m_Aliases.size() ||
      old_mod.m_Globals.size() != new_mod.m_Globals.size() ||
      old_mod.m_Interfaces.size() != new_mod.m_Interfaces.size() ||
      old_mod.m_Conformances.size() != new_mod.m_Conformances.size() ||
      old_mod.m_AssociatedDefinitions.size() !=
          new_mod.m_AssociatedDefinitions.size() ||
      old_mod.m_StatementRecords.size() != new_mod.m_StatementRecords.size() ||
      old_mod.m_ExplicitOwnerArgs.size() !=
          new_mod.m_ExplicitOwnerArgs.size() ||
      old_mod.m_StaticAsserts.size() != new_mod.m_StaticAsserts.size() ||
      old_mod.m_StdOnly.size() != new_mod.m_StdOnly.size() ||
      old_mod.m_PkgOnly.size() != new_mod.m_PkgOnly.size()) {
    return false;
  }
  const auto same_span_and_line = [&](Span a, Span b) {
    if (a.m_Start != b.m_Start || a.m_End != b.m_End ||
        a.m_End > old_unit.m_Source->m_Text.size() ||
        b.m_End > new_source.m_Text.size()) {
      return false;
    }
    if (old_unit.m_Source->Locate(a).m_Start != new_source.Locate(b).m_Start) {
      return false;
    }
    const std::string_view os(old_unit.m_Source->m_Text.data() + a.m_Start,
                              a.m_End - a.m_Start);
    const std::string_view ns(new_source.m_Text.data() + b.m_Start,
                              b.m_End - b.m_Start);
    return os == ns;
  };
  // Constants, static globals, and static_asserts keep their checked ASTs from
  // old_unit: require their spans and lines to stay exact against new_source.
  for (size_t i = 0; i < old_mod.m_Constants.size(); ++i) {
    if (!same_span_and_line(old_mod.m_Constants[i].m_Span,
                            new_mod.m_Constants[i].m_Span)) {
      return false;
    }
  }
  for (size_t i = 0; i < old_mod.m_Globals.size(); ++i) {
    if (!same_span_and_line(old_mod.m_Globals[i].m_Span, new_mod.m_Globals[i].m_Span)) {
      return false;
    }
  }
  for (size_t i = 0; i < old_mod.m_StaticAsserts.size(); ++i) {
    if (!same_span_and_line(old_mod.m_StaticAsserts[i].m_Span,
                            new_mod.m_StaticAsserts[i].m_Span)) {
      return false;
    }
  }
  if (!old_mod.m_SynthesizedMethods.empty()) {
    for (size_t i = 0; i < old_mod.m_Conformances.size(); ++i) {
      if (!same_span_and_line(old_mod.m_Conformances[i].m_Span,
                              new_mod.m_Conformances[i].m_Span)) {
        return false;
      }
    }
    for (size_t i = 0; i < old_mod.m_Interfaces.size(); ++i) {
      if (!same_span_and_line(old_mod.m_Interfaces[i].m_Span,
                              new_mod.m_Interfaces[i].m_Span)) {
        return false;
      }
    }
  }
  std::vector<std::pair<Span, Span>> body_pairs;
  body_pairs.reserve(old_mod.m_Functions.size());
  for (size_t i = 0; i < old_mod.m_Functions.size(); ++i) {
    const auto& of = old_mod.m_Functions[i];
    const auto& nf = new_mod.m_Functions[i];
    if (of.m_AsyncFunction || nf.m_AsyncFunction || of.m_Closure || nf.m_Closure ||
        of.m_Placeholder || nf.m_Placeholder || of.m_PartialBody ||
        nf.m_PartialBody || of.m_Instance || nf.m_Instance || of.m_Poisoned) {
      return false;
    }
    if (of.m_Name != nf.m_Name || of.m_Parameters.size() != nf.m_Parameters.size() ||
        of.m_PublicSymbol != nf.m_PublicSymbol || of.m_ConstFn != nf.m_ConstFn ||
        of.m_CAbi != nf.m_CAbi || of.m_UnsafeFunction != nf.m_UnsafeFunction ||
        of.m_NeverResult != nf.m_NeverResult || of.m_Test != nf.m_Test ||
        of.m_Bench != nf.m_Bench || of.m_PanicHook != nf.m_PanicHook ||
        of.m_InlineHint != nf.m_InlineHint ||
        of.m_TargetFeatures != nf.m_TargetFeatures || of.m_Builtin != nf.m_Builtin ||
        of.m_ExpressionBody != nf.m_ExpressionBody) {
      return false;
    }
    const bool replaceable =
        of.m_Generics.empty() && nf.m_Generics.empty() && of.m_OwnerGenerics == 0 &&
        !of.m_ConstFn && !of.m_Builtin && of.m_CAbi != Function::CAbi::Extern &&
        of.m_Body && nf.m_Body && of.m_Body->m_Kind == Stmt::Kind::Block &&
        nf.m_Body->m_Kind == Stmt::Kind::Block && !of.m_ExpressionBody &&
        !of.m_DefaultBodyTemplate && !of.m_HasDefaultBody &&
        !StmtHasConstFor(*nf.m_Body);
    if (replaceable) {
      const Span old_sp = of.m_LazyBody.m_End != 0 ? of.m_LazyBody : of.m_Body->m_Span;
      const Span new_sp = nf.m_Body->m_Span;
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
      if (of.m_SummarySkipped || of.m_LazyBody.m_End != 0 ||
          !same_span_and_line(of.m_Span, nf.m_Span)) {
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
  Source old_lex_src{old_unit.m_Source->m_Path, old_unit.m_Source->m_Text, {}};
  std::vector<Token> old_tokens;
  if (!TryLex(old_lex_src, old_tokens) || !old_lex_src.m_Diagnostics.empty()) {
    return false;
  }
  return SameTokensOutsideBodies(*old_unit.m_Source, old_tokens, old_bodies,
                                 new_source, new_tokens, new_bodies);
}

}  // namespace Agni
