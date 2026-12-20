#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/parser_internal.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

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
      e.args.push_back(ParseExpression());
    } while (Eat(",") && !At("}"));
  }
  e.span.end = Need("}").span.end;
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
  auto match = make_expr();
  match->kind = Expr::Match;
  match->text = "if";
  match->span.start = t.span.start;
  auto then = make_match_arm();
  const size_t outer_locals = local_names_.size();
  if (Eat("let")) {
    then->span.start = Peek().span.start;
    match->text = "if let";
    if (LetNameForm()) {
      // D1120: `if let name = optional { a } else { b }`: the then arm binds
      // the payload as its one binding, with no pattern (checker if_let_name).
      then->bindings.push_back(ParseIdentifier().text);
    } else {
      ParseMatchPattern(*then);
    }
    Need("=");
    match->args.push_back(ParseExpression(1, false));
    local_names_.insert(local_names_.end(), then->bindings.begin(),
                        then->bindings.end());
  } else {
    match->args.push_back(ParseExpression(1, false));
    then->span.start = Peek().span.start;
  }
  ParseIfArm(*then);
  local_names_.resize(outer_locals);
  auto otherwise = make_match_arm();
  otherwise->wildcard = true;
  if (!At("else")) {
    FailNote("E0003", "an `if` expression needs an `else` arm", Peek().span,
             "its value is needed whichever way the condition goes: `if c { a "
             "} else "
             "{ b }`; a statement `if (c) { .. }` (at the start of a "
             "statement) needs "
             "no `else`");
  }
  otherwise->span.start = Take().span.start;
  if (At("if")) {
    const auto word = Take();
    otherwise->expr = ParseIfExpression(word);
    TreeLimit(*otherwise->expr);
    otherwise->span.end = otherwise->expr->span.end;
  } else {
    ParseIfArm(*otherwise);
  }
  match->arms.push_back(std::move(then));
  match->arms.push_back(std::move(otherwise));
  match->span.end = tokens_[position_ - 1].span.end;
  return match;
}

std::vector<MatchValuePattern> Parser::ParseValuePatterns() {
  std::vector<MatchValuePattern> list;
  do {
    MatchValuePattern pattern;
    pattern.span.start = Peek().span.start;
    pattern.low = ParsePatternLiteral();
    if (Eat("..")) {
      pattern.exclusive = true;
      pattern.high = ParsePatternLiteral();
    } else if (Eat("..=")) {
      pattern.high = ParsePatternLiteral();
    }
    pattern.span.end = tokens_[position_ - 1].span.end;
    list.push_back(std::move(pattern));
  } while (Eat("|"));
  return list;
}

std::shared_ptr<MatchPattern> Parser::ParseMatchPattern(
    std::vector<std::string>& out_bindings) {
  Guard guard(*this);
  auto p = std::make_shared<MatchPattern>();
  if (Eat("_")) {
    p->kind = MatchPattern::Kind::Wildcard;
    p->span = tokens_[position_ - 1].span;
    return p;
  }
  if (Eat("true") || Eat("false")) {
    p->kind = MatchPattern::Kind::Bool;
    p->span = tokens_[position_ - 1].span;
    p->bool_val = tokens_[position_ - 1].text == "true";
    return p;
  }
  if (At("-") || Peek().kind == Token::kNumber || Peek().kind == Token::kChar) {
    p->kind = MatchPattern::Kind::Value;
    p->span.start = Peek().span.start;
    p->values = ParseValuePatterns();
    p->span.end = tokens_[position_ - 1].span.end;
    return p;
  }
  if (At("(")) {
    p->kind = MatchPattern::Kind::Tuple;
    const auto opening = Need("(");
    Mark(opening, SyntaxLayout::kList);
    if (At(")")) {
      source_.fail("E0003", "a tuple pattern needs at least 2 elements",
                   Span{opening.span.start, Peek().span.end});
    }
    while (!At(")")) {
      if (Eat("..")) {
        p->rest = true;
        if (Eat(",") && !At(")")) {
          source_.fail("E0003",
                       "'..' must be the last element of a tuple pattern",
                       Peek().span);
        }
        break;
      }
      const size_t idx = p->arity++;
      auto sub = ParseMatchPattern(out_bindings);
      p->entries.push_back(
          MatchPattern::Entry{std::to_string(idx), sub->span, sub});
      if (!Eat(",")) {
        break;
      }
    }
    const auto closing = Need(")");
    p->span = {opening.span.start, closing.span.end};
    if (p->arity == 0) {
      source_.fail("E0003", "expected a match pattern instead of '(..)'",
                   p->span);
    }
    if (p->arity == 1 && !p->rest) {
      source_.fail(
          "E0003",
          "a single-element tuple pattern is not valid (tuples have at least 2 "
          "elements)",
          p->span);
    }
    return p;
  }
  if (At("{") || TypedStructPatternFollows()) {
    p->kind = MatchPattern::Kind::Struct;
    p->span.start = Peek().span.start;
    if (!At("{")) {
      p->struct_type = ParseType();
    }
    const auto opening = Need("{");
    Mark(opening, SyntaxLayout::kList);
    while (!At("}")) {
      if (Eat("..")) {
        p->rest = true;
        if (Eat(",") && !At("}")) {
          source_.fail("E0003",
                       "'..' must be the last item in a struct pattern",
                       Peek().span);
        }
        break;
      }
      if (At("var")) {
        source_.fail("E0003", "match bindings are immutable (omit `var`)",
                     Peek().span);
      }
      const auto field = ParseIdentifier();
      if (Eat(":")) {
        auto sub = ParseMatchPattern(out_bindings);
        p->entries.push_back(MatchPattern::Entry{field.text, field.span, sub});
      } else {
        auto leaf = std::make_shared<MatchPattern>();
        leaf->kind = MatchPattern::Kind::Binding;
        leaf->span = field.span;
        leaf->name = field.text;
        out_bindings.push_back(field.text);
        p->entries.push_back(MatchPattern::Entry{field.text, field.span, leaf});
      }
      if (!Eat(",")) {
        break;
      }
    }
    const auto closing = Need("}");
    p->span.end = closing.span.end;
    return p;
  }
  if (ResultPatternFollows()) {
    // `ok(p)` / `err(p)` / `ok()`: the payload is the variant's one `payload`
    // field.
    p->kind = MatchPattern::Kind::Variant;
    const auto word = Take();
    p->span.start = word.span.start;
    p->name = word.text;
    Mark(Need("("), SyntaxLayout::kTight);
    if (!At(")")) {
      auto sub = ParseMatchPattern(out_bindings);
      p->entries.push_back(MatchPattern::Entry{"payload", sub->span, sub});
    }
    p->span.end = Need(")").span.end;
    return p;
  }
  if (At(".")) {
    // `.v` / `.v { f, f: p }`: the same payload forms as a variant arm
    // (D-C221).
    p->kind = MatchPattern::Kind::Variant;
    const auto dot = Need(".");
    Mark(dot, SyntaxLayout::kPrefix);
    p->span.start = dot.span.start;
    const auto name = ParseIdentifier();
    p->name = '.' + name.text;
    p->span.end = name.span.end;
    if (Eat("{")) {
      MarkPrevious(SyntaxLayout::kList);
      while (!At("}")) {
        const auto field = ParseIdentifier();
        if (Eat(":")) {
          auto sub = ParseMatchPattern(out_bindings);
          p->entries.push_back(
              MatchPattern::Entry{field.text, field.span, sub});
        } else {
          auto leaf = std::make_shared<MatchPattern>();
          leaf->kind = MatchPattern::Kind::Binding;
          leaf->span = field.span;
          leaf->name = field.text;
          out_bindings.push_back(field.text);
          p->entries.push_back(
              MatchPattern::Entry{field.text, field.span, leaf});
        }
        if (!Eat(",")) {
          break;
        }
      }
      p->span.end = Need("}").span.end;
    }
    return p;
  }
  if (At("var")) {
    source_.fail("E0003", "match bindings are immutable (omit `var`)",
                 Peek().span);
  }
  const auto id = ParseIdentifier();
  if (id.text == "_") {
    p->kind = MatchPattern::Kind::Wildcard;
    p->span = id.span;
    return p;
  }
  p->kind = MatchPattern::Kind::Binding;
  p->span = id.span;
  p->name = id.text;
  out_bindings.push_back(id.text);
  return p;
}

template <typename Target>
void Parser::ParseVariantArmPattern(Target& out) {
  out.span.start = Peek().span.start;
  if (At("ok") || At("err")) {
    out.positional = true;
    out.variant = '.' + Take().text;
    Mark(Need("("), SyntaxLayout::kTight);
    if (!At(")")) {
      out.fields.push_back("payload");
      if (SubPatternFollows()) {
        out.payload_patterns.push_back(ParseMatchPattern(out.bindings));
      } else {
        out.bindings.push_back(ParseIdentifier().text);
      }
    }
    Need(")");
  } else {
    Mark(Need("."), SyntaxLayout::kPrefix);
    out.variant = '.' + ParseIdentifier().text;
    if (Eat("{")) {
      MarkPrevious(SyntaxLayout::kList);
      bool has_sub = false;
      std::vector<std::shared_ptr<MatchPattern>> sub_pats;
      if (!At("}")) {
        do {
          const auto field = ParseIdentifier();
          out.fields.push_back(field.text);
          if (Eat(":")) {
            if (SubPatternFollows()) {
              has_sub = true;
              auto sub = ParseMatchPattern(out.bindings);
              sub_pats.push_back(std::move(sub));
            } else {
              auto b = ParseIdentifier();
              out.bindings.push_back(b.text);
              auto leaf = std::make_shared<MatchPattern>();
              if (b.text == "_") {
                leaf->kind = MatchPattern::Kind::Wildcard;
              } else {
                leaf->kind = MatchPattern::Kind::Binding;
                leaf->name = b.text;
              }
              leaf->span = b.span;
              sub_pats.push_back(std::move(leaf));
            }
          } else {
            out.bindings.push_back(field.text);
            auto leaf = std::make_shared<MatchPattern>();
            leaf->kind = MatchPattern::Kind::Binding;
            leaf->name = field.text;
            leaf->span = field.span;
            sub_pats.push_back(std::move(leaf));
          }
        } while (Eat(",") && !At("}"));
      }
      Need("}");
      if (has_sub) {
        out.payload_patterns = std::move(sub_pats);
      }
    }
  }
  out.span.end = tokens_[position_ - 1].span.end;
}

std::vector<std::string> Parser::SortedBindingNames(
    const std::vector<std::string>& raw, bool& has_duplicate) {
  std::vector<std::string> names;
  has_duplicate = false;
  for (const auto& b : raw) {
    if (b != "_") {
      names.push_back(b);
    }
  }
  std::sort(names.begin(), names.end());
  for (size_t i = 1; i < names.size(); ++i) {
    if (names[i] == names[i - 1]) {
      has_duplicate = true;
    }
  }
  return names;
}

void Parser::ParseMatchPattern(MatchArm& arm) {
  if (Eat("_")) {
    arm.wildcard = true;
    if (At("|")) {
      source_.fail("E0003", "alternative `|` patterns cannot follow `_`",
                   Peek().span);
    }
  } else if (At("ok") || At("err") || At(".")) {
    ParseVariantArmPattern(arm);
    if (At("|")) {
      bool dup0 = false;
      const auto base_names = SortedBindingNames(arm.bindings, dup0);
      if (dup0) {
        source_.fail("E0101", "duplicate binding name in `|` match pattern",
                     arm.span);
      }
      while (Eat("|")) {
        if (!At("ok") && !At("err") && !At(".")) {
          source_.fail(
              "E0003",
              "alternative `|` patterns after a variant must name `.variant`, "
              "`ok(...)`, or `err(...)`",
              Peek().span);
        }
        MatchArm::PatternAlternative alt;
        ParseVariantArmPattern(alt);
        bool dup_alt = false;
        const auto alt_names = SortedBindingNames(alt.bindings, dup_alt);
        if (dup_alt) {
          source_.fail("E0101", "duplicate binding name in `|` match pattern",
                       alt.span);
        }
        if (alt_names != base_names) {
          source_.fail("E0102",
                       "alternative patterns in `|` must bind the same names",
                       alt.span);
        }
        arm.alternatives.push_back(std::move(alt));
      }
    }
  } else if (At("(") || At("{") || TypedStructPatternFollows()) {
    arm.is_struct_pattern = true;
    arm.pattern = ParseMatchPattern(arm.bindings);
    if (At("|")) {
      source_.fail(
          "E0003",
          "alternative `|` patterns are not supported on tuple/struct patterns",
          Peek().span);
    }
  } else {
    // Integer / char literal, `a..=b` and half-open `a..b` (D-C220) range
    // patterns,
    // `|`-separated (D650).
    arm.values = ParseValuePatterns();
  }
}

E Parser::ParsePatternLiteral() {
  auto start = Peek().span.start;
  bool negative = Eat("-");
  auto t = Take();
  if (t.kind != Token::kNumber && t.kind != Token::kChar) {
    source_.fail(
        "E0003",
        "expected a pattern: `_`, `.variant`, or an integer / char literal",
        t.span);
  }
  if (negative && t.kind == Token::kChar) {
    source_.fail(
        "E0003",
        "negative char literal: a char or byte pattern cannot be negated",
        {start, t.span.end});
  }
  auto value = make_expr();
  value->kind = Expr::Integer;
  value->text = t.text;
  if (t.kind == Token::kChar) {
    value->literal =
        t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
    size_t at = t.span.start;
    value->text = std::to_string(ScanCharLiteral(source_, at));
  }
  value->span = t.span;
  if (!negative) {
    return value;
  }
  auto unary = make_expr();
  unary->kind = Expr::Unary;
  unary->text = "-";
  unary->span = {start, t.span.end};
  unary->args.push_back(std::move(value));
  return unary;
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
  ScanInterpolated(source_, t.span.start, &holes, 0, scans_.get());
  std::vector<std::string> segments;
  if (t.text.starts_with("$\"\"\"")) {
    // Each hole reads as one U+0001 byte, so decode_raw sees the line structure
    // (newlines inside a hole are not content lines), the marks map its error
    // offsets back to the source, and the value splits at the holes. Copying
    // only this level's own text keeps nested `$"""` linear (a full copy per
    // level was O(size x depth)).
    std::string masked;
    std::vector<RawHoleMark> marks;
    size_t at = t.span.start + 1;
    for (const auto& hole : holes) {
      masked.append(source_.text, at, hole.open - at);
      marks.push_back({masked.size(), hole.close + 1 - hole.open});
      masked += '\x01';
      at = hole.close + 1;
    }
    masked.append(source_.text, at, t.span.end - at);
    if (static_cast<size_t>(std::count(masked.begin(), masked.end(), '\x01')) !=
        holes.size()) {
      source_.fail("E0007",
                   "an interpolated raw text literal cannot hold U+0001",
                   t.span);
    }
    const auto value = DecodeRawMasked(
        source_, Token{masked, {t.span.start + 1, t.span.end}, Token::kText},
        marks);
    size_t from = 0;
    for (size_t i = 0; i <= holes.size(); ++i) {
      const size_t to =
          i < holes.size() ? value.find('\x01', from) : value.size();
      segments.push_back(CollapseBraces(
          std::string_view(value).substr(from, to - from), false));
      from = to + 1;
    }
  } else {
    size_t at = t.span.start + 2;
    for (size_t i = 0; i <= holes.size(); ++i) {
      const size_t to = i < holes.size() ? holes[i].open : t.span.end - 1;
      const auto text = CollapseBraces(
          std::string_view(source_.text).substr(at, to - at), true);
      // The segment's own span (quotes stand on `$"` / the braces): escape
      // errors point inside it, at the escape when no `{{` / `}}` collapsed.
      segments.push_back(DecodeText(
          source_, Token{'"' + text + '"', {at - 1, to + 1}, Token::kText}));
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
    const auto tokens =
        LexRange(source_, hole.open + 1, hole.split, nullptr, scans_.get());
    if (tokens.size() == 1) {
      source_.fail("E0007", "an interpolation hole needs an expression",
                   {hole.open, hole.close + 1});
    }
    Parser inner(source_, tokens, nullptr);
    inner.depth_ = depth_;
    inner.scans_ = scans_;
    auto value = inner.ParseExpression();
    if (inner.Peek().kind != Token::kEnd) {
      source_.fail(
          "E0003",
          "unexpected '" + inner.Peek().text + "' in an interpolation hole",
          inner.Peek().span);
    }
    result = join(std::move(result), std::move(value));
    if (hole.split != hole.close) {
      // R5.9a: the raw `,alignment:format` text and its source range; a handler
      // target reads it (D614), any other use refuses it (D600).
      result->link_name =
          source_.text.substr(hole.split, hole.close - hole.split);
      result->field_indices = {hole.split, hole.close};
    }
    if (!segments[i + 1].empty()) {
      result = join(std::move(result), text(std::move(segments[i + 1])));
    }
  }
  return result;
}

E Parser::ParseExpression(int lowest, bool named_initializer,
                          bool statement_match) {
  Guard guard(*this);
  E left;
  auto t = Take();
  if (t.text == "fn") {
    left = ParseClosureLiteral(t);
    if (lowest <= 13 && At("(")) {
      source_.fail("E0003", "parenthesize a closure literal before calling it",
                   Peek().span);
    }
    return left;
  }
  if (t.text == "async" && (At("|") || At("||"))) {
    FailNote(
        "E0003", "expected expression", Peek().span,
        "an async closure is `async fn(x: i32): i32 => ...` (no `|x|` syntax)");
  }
  if (t.text == "async" &&
      (At("fn") || (At("gen") && position_ + 1 < tokens_.size() &&
                    tokens_[position_ + 1].text == "fn"))) {
    left = ParseAsyncClosure(t);
    if (lowest <= 13 && At("(")) {
      source_.fail("E0003", "parenthesize a closure literal before calling it",
                   Peek().span);
    }
    return left;
  }
  if (t.text == "@" && !At("build")) {
    source_.fail(
        "E0122",
        "target annotations attach to top-level imports and declarations",
        t.span);
  }
  if (t.text == "if") {
    left = ParseIfExpression(t);  // D1107
  } else if (t.text == "match") {
    left = make_expr();
    left->kind = Expr::Match;
    left->args.push_back(ParseExpression(1, false));
    Mark(Need("{"), SyntaxLayout::kMatch);
    while (!At("}") && Peek().kind != Token::kEnd) {
      auto arm = make_match_arm();
      arm->span.start = Peek().span.start;
      if (AtCondition()) {  // H5.4b gated arm
        arm->target_conditions = GatedPart("match arm");
      }
      ParseMatchPattern(*arm);
      // R8 carry: arm bindings are locals for closure capture lists (guard +
      // body).
      const size_t outer_locals = local_names_.size();
      local_names_.insert(local_names_.end(), arm->bindings.begin(),
                          arm->bindings.end());
      if (Eat("if")) {  // L8 (D649) guard
        arm->guard = ParseExpression(1, false);
      }
      Need("=>");
      if (At("{")) {
        arm->body = ParseBlock();
        Eat(",");
      } else {
        arm->expr = ParseExpression();
        Need(",");
      }
      local_names_.resize(outer_locals);
      arm->span.end = tokens_[position_ - 1].span.end;
      if (!arm->target_conditions.empty()) {
        condition_blocks_.push_back(
            {{}, nullptr, left.get(), arm.get(), arm->span.start});
      }
      left->arms.push_back(std::move(arm));
    }
    Need("}");
  } else if (t.text == "@") {
    left = ParseEmbedding(t);
  } else if (t.text == "try") {
    left = make_expr();
    left->kind = Expr::Try;
    left->args.push_back(ParseExpression(kPrefixOperand, named_initializer));
  } else if (t.text == "await") {
    // R9 step 3: `try await f()` = `try (await f())` (spec 20).
    left = make_expr();
    left->kind = Expr::Await;
    left->args.push_back(ParseExpression(kPrefixOperand, named_initializer));
  } else if (t.text == ".") {
    Mark(t, SyntaxLayout::kPrefix);
    left = make_expr();
    left->kind = Expr::Variant;
    left->text = '.' + ParseIdentifier().text;
    if (named_initializer && Eat("{")) {
      ParseInitializer(*left);
      left->kind = Expr::Variant;
    }
  } else if (t.text == "new") {
    left = make_expr();
    left->kind = Expr::New;
    if (At("fn")) {
      // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` boxes the closure's
      // env; the checker coerces the `own Env` to `own Fn(..)`.
      auto keyword = Take();
      left->args.push_back(ParseClosureLiteral(keyword));
      left->span = {t.span.start, left->args[0]->span.end};
      return left;
    }
    if (AsyncClosureFollows()) {
      left->args.push_back(ParseAsyncClosure(Take()));
      left->span = {t.span.start, left->args[0]->span.end};
      return left;
    }
    auto value = make_expr();
    value->text = ParsePath(&value->module_segments);
    value->span.start = t.span.start;
    if (At("<")) {
      value->type_args = ParseTypeArguments();
    }
    Need("{");
    ParseInitializer(*value);
    left->args.push_back(std::move(value));
  } else if (t.text == "&" && RawAddressFollows()) {
    // `&raw place` / `&raw mut place` (D595: `raw` is contextual right after
    // `&`).
    Mark(t, SyntaxLayout::kPrefix);
    Take();
    left = make_expr();
    left->kind = Expr::RawAddress;
    left->text = Eat("mut") ? "&raw mut" : "&raw";
    left->args.push_back(ParseExpression(kPrefixOperand, named_initializer));
  } else if (t.text == "&" || t.text == "*" || t.text == "move") {
    if (t.text != "move") {
      Mark(t, SyntaxLayout::kPrefix);
    }
    left = make_expr();
    left->kind = t.text == "&"   ? Expr::Borrow
                 : t.text == "*" ? Expr::Dereference
                                 : Expr::Move;
    left->text = t.text == "&" && Eat("mut") ? "&mut" : t.text;
    left->args.push_back(ParseExpression(kPrefixOperand, named_initializer));
  } else if (t.text == "-" || t.text == "-%" || t.text == "+" ||
             t.text == "!" || t.text == "~") {
    Mark(t, SyntaxLayout::kPrefix);
    left = make_expr();
    left->kind = Expr::Unary;
    left->text = t.text;
    left->args.push_back(ParseExpression(kPrefixOperand, named_initializer));
  } else if (t.text == "(") {
    if (At(")")) {
      source_.fail("E0003", "empty tuple literal '()' does not exist",
                   Peek().span);
    }
    const auto check_named = [&] {
      if (Peek().kind == Token::kWord && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == ":") {
        FailNote("E0003", "tuple elements cannot be named",
                 tokens_[position_ + 1].span, "use a struct for named fields");
      }
    };
    check_named();
    auto first = ParseExpression();
    if (Eat(",")) {
      if (At(")")) {
        source_.fail("E0003",
                     "tuples require at least 2 elements (no 1-tuples)",
                     Peek().span);
      }
      Mark(t, SyntaxLayout::kList);
      left = make_expr();
      left->kind = Expr::Initializer;
      left->text = "$tuple";
      left->args.push_back(std::move(first));
      while (!At(")")) {
        check_named();
        left->args.push_back(ParseExpression());
        if (!Eat(",")) {
          break;
        }
      }
      Need(")");
      left->field_names.reserve(left->args.size());
      for (size_t i = 0; i < left->args.size(); ++i) {
        left->field_names.push_back(std::to_string(i));
      }
    } else {
      Need(")");
      left = std::move(first);
      left->parenthesized = true;
    }
  } else if (t.text == "[") {
    Mark(t, SyntaxLayout::kList);
    left = make_expr();
    left->kind = Expr::ArrayLiteral;
    if (!At("]")) {
      left->args.push_back(ParseExpression());
      if (Eat(";")) {
        left->kind = Expr::ArrayRepeat;
        AstArenaPauseGuard pause;
        left->count = to_shared_expr(ParseExpression());
      } else {
        while (Eat(",") && !At("]")) {
          left->args.push_back(ParseExpression());
        }
      }
    }
    Need("]");
  } else if (t.kind == Token::kText && t.text.front() == '$') {
    left = ParseInterpolated(t);
  } else {
    left = make_expr();
    left->text = t.text;
    if (t.text == "{") {
      left->text.clear();
      ParseInitializer(*left);
    } else if (t.kind == Token::kNumber) {
      left->kind = Expr::Integer;
    } else if (t.kind == Token::kChar) {
      left->kind = Expr::Integer;
      left->literal =
          t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
      size_t at = t.span.start;
      left->text = std::to_string(ScanCharLiteral(source_, at));
    } else if (t.kind == Token::kText &&
               (t.text.front() == 'c' || t.text.front() == 'w')) {
      // R6a.9f: a C string literal (static CStr / WStr, NUL appended in
      // lowering).
      left->kind = Expr::Integer;
      left->literal =
          t.text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
      c_text_literals_ = true;
      left->text = DecodeCText(source_, t);
    } else if (t.kind == Token::kText && t.text.front() == 'b') {
      // R6a.9g: a byte string literal, a static `Slice<u8>` like
      // `@build::embed`.
      left->kind = Expr::Integer;
      left->literal = Expr::Literal::Bytes;
      left->text = DecodeByteText(source_, t);
    } else if (t.kind == Token::kText) {
      // A string literal: a static StringView over its decoded UTF-8 bytes (R2
      // step 3). An Integer node like char literals, so borrow analysis sees a
      // constant.
      left->kind = Expr::Integer;
      left->literal = Expr::Literal::Text;
      text_literals_ = true;
      left->text = DecodeText(source_, t);
    } else if (t.kind == Token::kFloatNumber) {
      left->kind = Expr::Float;
    } else if (t.text == "true" || t.text == "false") {
      left->kind = Expr::Boolean;
    } else if (t.text == "null") {
      left->kind = Expr::Null;
    } else if (t.text == "try") {
      source_.fail("E0901",
                   "expression feature '" + t.text + "' is not implemented",
                   t.span);
    } else if (t.kind == Token::kWord) {
      ValidateIdentifier(t);
      left->kind = Expr::Name;
      while (Eat("::")) {
        left->text += '.' + ParseIdentifier().text;
        ++left->module_segments;
      }
      if (TypeArgumentsFollow()) {
        left->type_args = ParseTypeArguments();
      }
    } else if (t.text == "|" || t.text == "||") {
      FailNote("E0003", "expected expression", t.span,
               "a closure is `fn(x: i32): i32 => x + 1` (no `|x|` syntax)");
    } else {
      source_.fail("E0003", "expected expression", t.span);
    }
  }
  left->span = {t.span.start, tokens_[position_ - 1].span.end};
  TreeLimit(*left);
  if (statement_match && left->kind == Expr::Match &&
      std::any_of(left->arms.begin(), left->arms.end(), [](const auto& arm) {
        return static_cast<bool>(arm->body);
      })) {
    return left;
  }
  while (true) {
    if (At("::")) {
      source_.fail("E0003",
                   "'::' qualifies modules; use '.' for type/value members",
                   Peek().span);
    }
    if (named_initializer && At("{") && left->kind == Expr::Name &&
        lowest <= 13) {
      Take();
      ParseInitializer(*left);
      continue;
    }
    if (At("(") && lowest <= 13) {
      if (left->kind == Expr::Variant) {
        source_.fail("E0102", "an enum variant is not callable", left->span);
      }
      if ((left->kind != Expr::Name && left->kind != Expr::Member) ||
          left->parenthesized) {
        // R4d d2: a call through a function pointer value (`(s.f)(x)`,
        // `a[i](x)`): a Call with empty text, args[0] = the callee.
        auto callee = std::move(left);
        left = make_expr();
        left->kind = Expr::Call;
        left->span = callee->span;
        left->args.push_back(std::move(callee));
        Mark(Take(), SyntaxLayout::kList);
        if (!At(")")) {
          do {
            left->args.push_back(ParseExpression());
          } while (Eat(",") && !At(")"));
        }
        left->span.end = Need(")").span.end;
        TreeLimit(*left);
        continue;
      }
      Mark(Take(), SyntaxLayout::kList);
      left->kind = left->kind == Expr::Member ? Expr::MethodCall : Expr::Call;
      if (left->kind == Expr::Call &&
          (left->text == "size_of" || left->text == "align_of" ||
           left->text == "offset_of")) {
        layout_query_used_ = true;
      }
      if (!At(")")) {
        do {
          left->args.push_back(ParseExpression());
        } while (Eat(",") && !At(")"));
      }
      left->span.end = Need(")").span.end;
      TreeLimit(*left);
      continue;
    }
    if (At("as") && lowest <= 12) {
      Take();
      auto cast = make_expr();
      cast->kind = Expr::Cast;
      cast->span.start = left->span.start;
      // D591: no pointer suffix after `as` (no cast makes a pointer), so
      // `x as u64 * 2` stays a multiplication.
      {
        // Restored on a failed type too, so later `T*` still parse as pointers.
        CastTypeScope scope(*this, true);
        cast->cast_type = ParseType();
      }
      cast->span.end = tokens_[position_ - 1].span.end;
      cast->args.push_back(std::move(left));
      TreeLimit(*cast);
      left = std::move(cast);
      continue;
    }
    if (At(".") && lowest <= 13 && position_ + 1 < tokens_.size() &&
        (tokens_[position_ + 1].kind == Token::kNumber ||
         tokens_[position_ + 1].kind == Token::kFloatNumber)) {
      const auto pure_digits = [](std::string_view text) {
        return !text.empty() && std::all_of(text.begin(), text.end(), Digit);
      };
      Take();
      auto tok = Take();
      if (tok.kind == Token::kNumber) {
        if (!pure_digits(tok.text)) {
          source_.fail("E0003", "tuple element index must be a decimal integer",
                       tok.span);
        }
        auto member = make_expr();
        member->kind = Expr::Member;
        member->text = tok.text;
        member->span = {left->span.start, tok.span.end};
        member->args.push_back(std::move(left));
        TreeLimit(*member);
        left = std::move(member);
        continue;
      }
      const auto dot = tok.text.find('.');
      const auto first =
          dot == std::string::npos ? std::string() : tok.text.substr(0, dot);
      const auto second =
          dot == std::string::npos ? std::string() : tok.text.substr(dot + 1);
      const bool second_ident = ValidIdentifier(second) || second == "new";
      if (dot == std::string::npos || !pure_digits(first) ||
          (!pure_digits(second) && !second_ident)) {
        source_.fail("E0003", "invalid member access after '.'", tok.span);
      }
      auto outer = make_expr();
      outer->kind = Expr::Member;
      outer->text = first;
      outer->span = {left->span.start, tok.span.start + dot};
      outer->args.push_back(std::move(left));
      TreeLimit(*outer);
      auto inner = make_expr();
      inner->kind = Expr::Member;
      inner->text = second;
      if (second_ident && TypeArgumentsFollow()) {
        inner->type_args = ParseTypeArguments();
      }
      inner->span = {outer->span.start, tokens_[position_ - 1].span.end};
      inner->args.push_back(std::move(outer));
      TreeLimit(*inner);
      left = std::move(inner);
      continue;
    }
    if (At(".") && left->kind == Expr::Name) {
      Take();
      left->type_args_on_type =
          left->type_args_on_type || left->type_args != nullptr;
      left->text += '.' + MemberName().text;
      left->span.end = tokens_[position_ - 1].span.end;
      // The checker expands a local-rooted dotted name into one Member node per
      // segment, and every later pass recurses through that chain: charge it as
      // expression depth here, before any tree is built.
      ++left->tree_depth;
      if (left->tree_depth > limits_.expression) {
        source_.fail(
            "E0002",
            "expression tree depth exceeds the compiler's stack-derived "
            "limit of " +
                std::to_string(limits_.expression),
            left->span);
      }
      // `S.m<T>(..)` / `value.m<T>(..)` (D468): a generic method's explicit
      // args. `Type<T>.m` keeps its args on the type.
      if (!left->type_args && TypeArgumentsFollow()) {
        left->type_args = ParseTypeArguments();
        left->span.end = tokens_[position_ - 1].span.end;
      }
      continue;
    }
    if (At(".") && lowest <= 13) {
      Take();
      auto member = make_expr();
      member->kind = Expr::Member;
      member->text = MemberName().text;
      // `p.f().cast<u8>()`: a generic method's explicit args after a call
      // result (H2.2a debt), same rule as the dotted-name path above.
      if (TypeArgumentsFollow()) {
        member->type_args = ParseTypeArguments();
      }
      member->span = {left->span.start, tokens_[position_ - 1].span.end};
      member->args.push_back(std::move(left));
      TreeLimit(*member);
      left = std::move(member);
      continue;
    }
    if (At("[") && lowest <= 13) {
      Mark(Take(), SyntaxLayout::kTight);
      auto index = make_expr();
      index->kind = Expr::Index;
      index->args.push_back(std::move(left));
      // L1 (D632): `xs[a..b]` / `[a..=b]` / `[..b]` / `[a..]` / `[..]` is a
      // view of the source (args = base, start [, end]; no end = to the
      // length).
      if (At("..") || At("..=")) {
        index->args.push_back(Synthetic(Expr::Integer, "0", Peek().span));
      } else {
        index->args.push_back(ParseExpression());
      }
      if (At("..") || At("..=")) {
        index->range_index = true;
        const auto dots = Take();
        if (!At("]")) {
          auto end = ParseExpression();
          if (dots.text == "..=") {
            auto bump = Synthetic(Expr::Binary, "+", end->span);
            bump->args.push_back(std::move(end));
            bump->args.push_back(Synthetic(Expr::Integer, "1", dots.span));
            end = std::move(bump);
          }
          index->args.push_back(std::move(end));
        } else if (dots.text == "..=") {
          source_.fail("E0003", "an inclusive range `..=` needs an end",
                       dots.span);
        }
      }
      index->span = {index->args[0]->span.start, Need("]").span.end};
      TreeLimit(*index);
      left = std::move(index);
      continue;
    }
    int p = Precedence(Peek().text);
    if (p < lowest || p == 0) {
      break;
    }
    auto op = Take();
    auto right =
        ParseExpression(op.text == "??" ? p : p + 1, named_initializer);
    bool comparison = p == 7 || p == 8;
    if (comparison && !left->parenthesized && left->kind == Expr::Binary &&
        (Precedence(left->text) == 7 || Precedence(left->text) == 8)) {
      source_.fail("E0004",
                   "chained comparisons require explicit boolean operations",
                   op.span);
    }
    auto binary = make_expr();
    binary->kind = Expr::Binary;
    binary->text = op.text;
    binary->span = {left->span.start, right->span.end};
    binary->args.push_back(std::move(left));
    binary->args.push_back(std::move(right));
    TreeLimit(*binary);
    left = std::move(binary);
  }
  return left;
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

[[noreturn]] void Parser::FailAsyncGenerator(Span span, const char* message) {
  diagnostic_rules::fail(
      source_, diagnostic_rules::async_generator, span, message,
      "async-generator",
      "Use `async fn` or implement `std::iter::Iterator` with `type Item = "
      "...;`.",
      "async gen", {{"syntax", span, "async generator syntax"}});
}

E Parser::ParseAsyncClosure(const Token& async_tok) {
  if (Eat("gen")) {
    Span err_span = async_tok.span;
    err_span.end = tokens_[position_ - 1].span.end;
    FailAsyncGenerator(err_span, "`async gen fn` closures have been removed");
  }
  const auto fn_kw = Take();
  return ParseClosureLiteral(fn_kw, /*async_closure=*/true,
                             /*span_start=*/async_tok.span.start);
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
        source_.fail(
            "E0003",
            "a closure capture list holds only 'move name' entries (other "
            "captures borrow implicitly)",
            Peek().span);
      }
      const auto name = ParseIdentifier();
      if (std::ranges::find(local_names_, name.text) == local_names_.end()) {
        source_.fail("E0100",
                     "closure capture '" + name.text +
                         "' names no enclosing parameter or local",
                     name.span);
      }
      if (std::ranges::find(moves, name.text) != moves.end()) {
        source_.fail("E0003", "closure captures '" + name.text + "' twice",
                     name.span);
      }
      moves.push_back(name.text);
      if (!Eat(",")) {
        break;
      }
    }
    Need("]");
  }
  if (!At("(") && !At("<")) {
    source_.fail("E0003", "expected '(' after 'fn' in a closure literal",
                 Peek().span);
  }
  Function f;
  f.closure_moves = std::move(moves);
  f.name = "$closure" + std::to_string(closure_count_++);
  f.span = t.span;
  if (span_start != SIZE_MAX) {
    f.span.start = span_start;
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
  if (!f.generics.empty()) {
    source_.fail("E0003",
                 "a closure cannot declare type parameters; use a named fn",
                 t.span);
  }
  if (!f.parameters.empty() && f.parameters.back().params) {
    source_.fail("E0124",
                 "a closure cannot take a `params` parameter; use a named fn",
                 f.parameters.back().span);
  }
  type_parameter_names_ = std::move(saved_types);
  enclosing_generics_ = outer_generics;
  for (const auto& p : f.parameters) {
    // A capture the parameter shadows would be silently dropped by the checker
    // scan.
    if (std::ranges::find(f.closure_moves, p.name) != f.closure_moves.end()) {
      source_.fail(
          "E0100",
          "closure capture '" + p.name + "' is shadowed by a parameter",
          p.span);
    }
    local_names_.push_back(p.name);
  }
  if (At("=>")) {
    f.body = ParseExpressionBody(f, true);
  } else if (At("{")) {
    f.body = ParseBlock();
  } else {
    source_.fail("E0003",
                 "expected a closure body: '{ .. }' or '=> expression'",
                 Peek().span);
  }
  local_names_ = saved_locals;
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
  f.span.end = f.body->span.end;
  auto name = make_expr();
  name->kind = Expr::Name;
  name->text = f.name;
  name->span = f.span;
  closures_.push_back(std::move(f));
  return name;
}

S Parser::ParseExpressionBody(Function& f, bool closure) {
  auto arrow = Need("=>");
  if (At("{")) {
    source_.fail(
        "E0003",
        "an expression body cannot be a block; use a block body without '=>'",
        Peek().span);
  }
  auto statement = make_stmt();
  statement->span.start = Peek().span.start;
  const bool plain_void = f.result.form == Type::Named && !f.result.args &&
                          (f.result.name == "void" || f.result.name == "never");
  statement->kind = plain_void ? Stmt::Expression : Stmt::Return;
  statement->expr = ParseExpression();
  // A closure's `=> e` ends with the expression (the enclosing statement owns
  // the `;`).
  const auto end = closure ? statement->expr->span.end : Need(";").span.end;
  statement->span.end = end;
  auto b = make_stmt();
  b->kind = Stmt::Block;
  b->span = {arrow.span.start, end};
  b->statements.push_back(std::move(statement));
  f.expression_body = true;
  return b;
}

}  // namespace crux::syntax_internal
