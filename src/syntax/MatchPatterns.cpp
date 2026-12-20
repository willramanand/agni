#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "model/arena.h"
#include "model/ast.h"
#include "source/span.h"
#include "syntax/layout.h"
#include "syntax/literals.h"
#include "syntax/parser_internal.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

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

}  // namespace crux::syntax_internal
