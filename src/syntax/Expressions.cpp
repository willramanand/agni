#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::syntax_internal {

int Parser::Precedence(const std::string& op) {
  if (op == "??") {
    return 1;
  }
  if (op == "||") {
    return 2;
  }
  if (op == "&&") {
    return 3;
  }
  if (op == "|") {
    return 4;
  }
  if (op == "^") {
    return 5;
  }
  if (op == "&") {
    return 6;
  }
  if (op == "==" || op == "!=") {
    return 7;
  }
  if (op == "<" || op == "<=" || op == ">" || op == ">=") {
    return 8;
  }
  if (op == "<<" || op == ">>") {
    return 9;
  }
  if (op == "+" || op == "-" || op == "+%" || op == "-%") {
    return 10;
  }
  if (op == "*" || op == "/" || op == "%" || op == "*%") {
    return 11;
  }
  return 0;
}

void Parser::ParseInitializer(Expr& e) {
  MarkPrevious(SyntaxLayout::kList);
  e.kind = Expr::Initializer;
  if (!At("}")) {
    do {
      if (At("..")) {  // RF1.a (D1026): `{ a: 1, .. }` = the rest take defaults
        Take();
        e.rest_defaults = true;
        break;
      }
      e.field_names.push_back(ParseIdentifier().text);
      Need(":");
      auto val = ParseExpression();
      if (stopped_) {
        return;
      }
      e.args.push_back(std::move(val));
    } while (Eat(",") && !At("}"));
  }
  auto rbrace = Need("}");
  if (stopped_) {
    return;
  }
  e.span.m_End = rbrace.span.m_End;
  TreeLimit(e);
}

E Parser::Synthetic(Expr::Kind kind, std::string text, Span span) {
  auto e = make_expr();
  e->kind = kind;
  e->text = std::move(text);
  e->span = span;
  return e;
}

S Parser::HiddenBinding(std::string_view name, bool mutable_binding, E value,
                        Span span) {
  auto st = make_stmt();
  st->kind = Stmt::Binding;
  st->name = name;
  st->mutable_binding = mutable_binding;
  st->expr = std::move(value);
  st->span = span;
  return st;
}

E Parser::ParseIfExpression(const Token& t) {
  Guard guard(*this);
  if (!guard) {
    return {};
  }
  auto match = make_expr();
  match->kind = Expr::Match;
  match->text = "if";
  match->span.m_Start = t.span.m_Start;
  auto then = make_match_arm();
  const size_t outer_locals = local_names_.size();
  if (Eat("let")) {
    then->span.m_Start = Peek().span.m_Start;
    match->text = "if let";
    if (LetNameForm()) {
      // D1120: `if let name = optional { a } else { b }`: the then arm binds
      // the payload as its one binding, with no pattern (checker if_let_name).
      then->bindings.push_back(ParseIdentifier().text);
    } else {
      ParseMatchPattern(*then);
    }
    Need("=");
    auto scrut = ParseExpression(1, false);
    if (stopped_) {
      local_names_.resize(outer_locals);
      return {};
    }
    match->args.push_back(std::move(scrut));
    local_names_.insert(local_names_.end(), then->bindings.begin(),
                        then->bindings.end());
  } else {
    auto cond = ParseExpression(1, false);
    if (stopped_) {
      return {};
    }
    match->args.push_back(std::move(cond));
    then->span.m_Start = Peek().span.m_Start;
  }
  ParseIfArm(*then);
  local_names_.resize(outer_locals);
  if (stopped_) {
    return {};
  }
  auto otherwise = make_match_arm();
  otherwise->wildcard = true;
  if (!At("else")) {
    FailNote("E0003", "an `if` expression needs an `else` arm", Peek().span,
             "its value is needed whichever way the condition goes: `if c { a "
             "} else "
             "{ b }`; a statement `if (c) { .. }` (at the start of a "
             "statement) needs "
             "no `else`");
    return {};
  }
  otherwise->span.m_Start = Take().span.m_Start;
  if (At("if")) {
    const auto word = Take();
    otherwise->expr = ParseIfExpression(word);
    if (stopped_) {
      return {};
    }
    TreeLimit(*otherwise->expr);
    if (stopped_) {
      return {};
    }
    otherwise->span.m_End = otherwise->expr->span.m_End;
  } else {
    ParseIfArm(*otherwise);
    if (stopped_) {
      return {};
    }
  }
  match->arms.push_back(std::move(then));
  match->arms.push_back(std::move(otherwise));
  match->span.m_End = tokens_[position_ - 1].span.m_End;
  return match;
}

std::string Parser::CollapseBraces(std::string_view text, bool escapes) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    out += text[i];
    if (escapes && text[i] == '\\' && i + 1 < text.size()) {
      out += text[++i];
      if (text[i] == 'u' && i + 1 < text.size() && text[i + 1] == '{') {
        for (++i; i < text.size() && text[i] != '}'; ++i) {
          out += text[i];
        }
        if (i < text.size()) {
          out += text[i];
        }
      }
    } else if ((text[i] == '{' || text[i] == '}') && i + 1 < text.size() &&
               text[i + 1] == text[i]) {
      ++i;
    }
  }
  return out;
}

E Parser::ParseInterpolated(const Token& t) {
  std::vector<InterpolationHole> holes;
  if (!scans_) {
    scans_ = std::make_shared<InterpolationScans>();
  }
  size_t scan_end = 0;
  if (!TryScanInterpolated(source_, t.span.m_Start, &holes, 0, scans_.get(),
                           scan_end)) {
    stopped_ = true;
    return {};
  }
  std::vector<std::string> segments;
  if (t.text.starts_with("$\"\"\"")) {
    // Each hole reads as one U+0001 byte, so decode_raw sees the line structure
    // (newlines inside a hole are not content lines), the marks map its error
    // offsets back to the source, and the value splits at the holes. Copying
    // only this level's own text keeps nested `$"""` linear (a full copy per
    // level was O(size x depth)).
    std::string masked;
    std::vector<RawHoleMark> marks;
    size_t at = t.span.m_Start + 1;
    for (const auto& hole : holes) {
      masked.append(source_.m_Text, at, hole.open - at);
      marks.push_back({masked.size(), hole.close + 1 - hole.open});
      masked += '\x01';
      at = hole.close + 1;
    }
    masked.append(source_.m_Text, at, t.span.m_End - at);
    if (static_cast<size_t>(std::count(masked.begin(), masked.end(), '\x01')) !=
        holes.size()) {
      Fail("E0007", "an interpolated raw text literal cannot hold U+0001",
           t.span);
      return {};
    }
    std::string value;
    if (!TryDecodeRawMasked(
            source_, Token{masked, {t.span.m_Start + 1, t.span.m_End}, Token::kText},
            marks, value)) {
      stopped_ = true;
      return {};
    }
    size_t from = 0;
    for (size_t i = 0; i <= holes.size(); ++i) {
      const size_t to =
          i < holes.size() ? value.find('\x01', from) : value.size();
      segments.push_back(CollapseBraces(
          std::string_view(value).substr(from, to - from), false));
      from = to + 1;
    }
  } else {
    size_t at = t.span.m_Start + 2;
    for (size_t i = 0; i <= holes.size(); ++i) {
      const size_t to = i < holes.size() ? holes[i].open : t.span.m_End - 1;
      const auto text = CollapseBraces(
          std::string_view(source_.m_Text).substr(at, to - at), true);
      // The segment's own span (quotes stand on `$"` / the braces): escape
      // errors point inside it, at the escape when no `{{` / `}}` collapsed.
      std::string decoded;
      if (!TryDecodeText(
              source_, Token{'"' + text + '"', {at - 1, to + 1}, Token::kText},
              decoded)) {
        stopped_ = true;
        return {};
      }
      segments.push_back(std::move(decoded));
      at = i < holes.size() ? holes[i].close + 1 : at;
    }
  }
  const auto text = [&](std::string value) {
    auto e = make_expr();
    e->kind = Expr::Integer;
    e->literal = Expr::Literal::Text;
    text_literals_ = true;
    e->text = std::move(value);
    e->span = t.span;
    return e;
  };
  const auto join = [&](E left, E right) {
    auto e = make_expr();
    e->kind = Expr::Binary;
    e->text = "+";
    e->interpolation = true;
    e->span = t.span;
    e->args.push_back(std::move(left));
    e->args.push_back(std::move(right));
    TreeLimit(*e);
    return e;
  };
  E result = text(std::move(segments[0]));
  for (size_t i = 0; i < holes.size(); ++i) {
    const auto& hole = holes[i];
    std::vector<Token> tokens;
    if (!TryLexRange(source_, hole.open + 1, hole.split, nullptr, tokens,
                     scans_.get())) {
      stopped_ = true;
      return {};
    }
    if (tokens.size() == 1) {
      Fail("E0007", "an interpolation hole needs an expression",
           {hole.open, hole.close + 1});
      return {};
    }
    Parser inner(source_, tokens, nullptr);
    inner.depth_ = depth_;
    inner.scans_ = scans_;
    auto value = inner.ParseExpression();
    if (inner.stopped_) {
      stopped_ = true;
      return {};
    }
    if (inner.Peek().kind != Token::kEnd) {
      Fail("E0003",
           "unexpected '" + inner.Peek().text + "' in an interpolation hole",
           inner.Peek().span);
      return {};
    }
    result = join(std::move(result), std::move(value));
    if (stopped_) {
      return {};
    }
    if (hole.split != hole.close) {
      // R5.9a: the raw `,alignment:format` text and its source range; a handler
      // target reads it (D614), any other use refuses it (D600).
      result->link_name =
          source_.m_Text.substr(hole.split, hole.close - hole.split);
      result->field_indices = {hole.split, hole.close};
    }
    if (!segments[i + 1].empty()) {
      result = join(std::move(result), text(std::move(segments[i + 1])));
      if (stopped_) {
        return {};
      }
    }
  }
  return result;
}

bool Parser::AsyncClosureFollows() const {
  if (!At("async")) {
    return false;
  }
  if (position_ + 1 < tokens_.size() && tokens_[position_ + 1].text == "fn") {
    return true;
  }
  return position_ + 2 < tokens_.size() &&
         tokens_[position_ + 1].text == "gen" &&
         tokens_[position_ + 2].text == "fn";
}

void Parser::FailAsyncGenerator(Span span, const char* message) {
  FailRule(diagnostic_rules::async_generator, span, message, "async-generator",
           "Use `async fn` or implement `std::iter::Iterator` with `type Item = "
           "...;`.",
           "async gen", {{"syntax", span, "async generator syntax"}});
}

E Parser::ParseAsyncClosure(const Token& async_tok) {
  if (Eat("gen")) {
    Span err_span = async_tok.span;
    err_span.m_End = tokens_[position_ - 1].span.m_End;
    FailAsyncGenerator(err_span, "`async gen fn` closures have been removed");
    return {};
  }
  const auto fn_kw = Take();
  return ParseClosureLiteral(fn_kw, /*async_closure=*/true,
                             /*span_start=*/async_tok.span.m_Start);
}

E Parser::ParseClosureLiteral(const Token& t, bool async_closure,
                              size_t span_start) {
  // R4d d4 (D751): `fn [move a, move b](..)` moves (copies, when copyable) each
  // named enclosing binding into the closure's env; only `move` entries exist
  // (spec 11).
  std::vector<std::string> moves;
  if (Eat("[")) {
    while (!At("]")) {
      if (!Eat("move")) {
        Fail("E0003",
             "a closure capture list holds only 'move name' entries (other "
             "captures borrow implicitly)",
             Peek().span);
        return {};
      }
      const auto name = ParseIdentifier();
      if (stopped_) {
        return {};
      }
      if (std::ranges::find(local_names_, name.text) == local_names_.end()) {
        Fail("E0100",
             "closure capture '" + name.text +
                 "' names no enclosing parameter or local",
             name.span);
        return {};
      }
      if (std::ranges::find(moves, name.text) != moves.end()) {
        Fail("E0003", "closure captures '" + name.text + "' twice", name.span);
        return {};
      }
      moves.push_back(name.text);
      if (!Eat(",")) {
        break;
      }
    }
    Need("]");
    if (stopped_) {
      return {};
    }
  }
  if (!At("(") && !At("<")) {
    Fail("E0003", "expected '(' after 'fn' in a closure literal", Peek().span);
    return {};
  }
  Function f;
  f.closure_moves = std::move(moves);
  f.name = "$closure" + std::to_string(closure_count_++);
  f.span = t.span;
  if (span_start != SIZE_MAX) {
    f.span.m_Start = span_start;
  }
  f.closure = true;
  f.async_function = async_closure;
  f.closure_outer = local_names_;
  auto saved_types = type_parameter_names_;
  const auto saved_locals = local_names_;
  auto outer_generics = enclosing_generics_;
  // The owner's declaration may follow the method. Name-only entries suffice
  // for this lexical decision. Declaration replaces the entire list with the
  // method's actual ordered binders, including inherited and added bounds.
  for (const auto& name : saved_types) {
    if (std::ranges::none_of(outer_generics, [&](const GenericParam& g) {
          return g.name == name;
        })) {
      GenericParam owner;
      owner.name = name;
      owner.span = t.span;
      outer_generics.push_back(std::move(owner));
    }
  }
  const size_t first_token = position_;
  ParseSignature(f);
  if (stopped_) {
    type_parameter_names_ = std::move(saved_types);
    local_names_ = saved_locals;
    enclosing_generics_ = std::move(outer_generics);
    return {};
  }
  if (!f.generics.empty()) {
    type_parameter_names_ = std::move(saved_types);
    local_names_ = saved_locals;
    enclosing_generics_ = std::move(outer_generics);
    Fail("E0003", "a closure cannot declare type parameters; use a named fn",
         t.span);
    return {};
  }
  if (!f.parameters.empty() && f.parameters.back().params) {
    type_parameter_names_ = std::move(saved_types);
    local_names_ = saved_locals;
    enclosing_generics_ = std::move(outer_generics);
    Fail("E0124", "a closure cannot take a `params` parameter; use a named fn",
         f.parameters.back().span);
    return {};
  }
  type_parameter_names_ = std::move(saved_types);
  enclosing_generics_ = outer_generics;
  for (const auto& p : f.parameters) {
    // A capture the parameter shadows would be silently dropped by the checker
    // scan.
    if (std::ranges::find(f.closure_moves, p.name) != f.closure_moves.end()) {
      local_names_ = saved_locals;
      Fail("E0100",
           "closure capture '" + p.name + "' is shadowed by a parameter",
           p.span);
      return {};
    }
    local_names_.push_back(p.name);
  }
  if (At("=>")) {
    f.body = ParseExpressionBody(f, true);
  } else if (At("{")) {
    f.body = ParseBlock();
  } else {
    local_names_ = saved_locals;
    Fail("E0003", "expected a closure body: '{ .. }' or '=> expression'",
         Peek().span);
    return {};
  }
  local_names_ = saved_locals;
  if (stopped_) {
    return {};
  }
  // d3 slice 7 (D755): a literal naming an enclosing type parameter (`fn(y: T):
  // T`) is generic over all of them; the checker makes a capturing one generic
  // too.
  for (size_t i = first_token; i < position_ && f.generics.empty(); ++i) {
    if (tokens_[i].kind == Token::kWord &&
        std::ranges::any_of(outer_generics, [&](const GenericParam& g) {
          return g.name == tokens_[i].text;
        })) {
      f.generics = outer_generics;
    }
  }
  f.span.m_End = f.body->span.m_End;
  auto name = make_expr();
  name->kind = Expr::Name;
  name->text = f.name;
  name->span = f.span;
  closures_.push_back(std::move(f));
  return name;
}

S Parser::ParseExpressionBody(Function& f, bool closure) {
  auto arrow = Need("=>");
  if (stopped_) {
    return {};
  }
  if (At("{")) {
    Fail("E0003",
         "an expression body cannot be a block; use a block body without '=>'",
         Peek().span);
    return {};
  }
  auto statement = make_stmt();
  statement->span.m_Start = Peek().span.m_Start;
  const bool plain_void = f.result.form == Type::Named && !f.result.args &&
                          (f.result.name == "void" || f.result.name == "never");
  statement->kind = plain_void ? Stmt::Expression : Stmt::Return;
  statement->expr = ParseExpression();
  if (stopped_) {
    return {};
  }
  // A closure's `=> e` ends with the expression (the enclosing statement owns
  // the `;`).
  const auto end = closure ? statement->expr->span.m_End : Need(";").span.m_End;
  if (stopped_) {
    return {};
  }
  statement->span.m_End = end;
  auto b = make_stmt();
  b->kind = Stmt::Block;
  b->span = {arrow.span.m_Start, end};
  b->statements.push_back(std::move(statement));
  f.expression_body = true;
  return b;
}

}  // namespace Agni::syntax_internal
