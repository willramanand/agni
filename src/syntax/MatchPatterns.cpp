#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::syntax_internal {

std::vector<MatchValuePattern> Parser::ParseValuePatterns() {
  std::vector<MatchValuePattern> list;
  if (stopped_) {
    return list;
  }
  do {
    MatchValuePattern pattern;
    pattern.span.m_Start = Peek().span.m_Start;
    pattern.low = ParsePatternLiteral();
    if (stopped_) {
      return {};
    }
    if (Eat("..")) {
      pattern.exclusive = true;
      pattern.high = ParsePatternLiteral();
    } else if (Eat("..=")) {
      pattern.high = ParsePatternLiteral();
    }
    if (stopped_) {
      return {};
    }
    pattern.span.m_End = tokens_[position_ - 1].span.m_End;
    list.push_back(std::move(pattern));
  } while (Eat("|"));
  return list;
}

std::shared_ptr<MatchPattern> Parser::ParseMatchPattern(
    std::vector<std::string>& out_bindings) {
  Guard guard(*this);
  if (!guard) {
    return nullptr;
  }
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
    p->span.m_Start = Peek().span.m_Start;
    p->values = ParseValuePatterns();
    if (stopped_) {
      return nullptr;
    }
    p->span.m_End = tokens_[position_ - 1].span.m_End;
    return p;
  }
  if (At("(")) {
    p->kind = MatchPattern::Kind::Tuple;
    const auto opening = Need("(");
    if (stopped_) {
      return nullptr;
    }
    Mark(opening, SyntaxLayout::kList);
    if (At(")")) {
      Fail("E0003", "a tuple pattern needs at least 2 elements",
           Span{opening.span.m_Start, Peek().span.m_End});
      return nullptr;
    }
    while (!At(")")) {
      if (Eat("..")) {
        p->rest = true;
        if (Eat(",") && !At(")")) {
          Fail("E0003", "'..' must be the last element of a tuple pattern",
               Peek().span);
          return nullptr;
        }
        break;
      }
      const size_t idx = p->arity++;
      auto sub = ParseMatchPattern(out_bindings);
      if (stopped_) {
        return nullptr;
      }
      p->entries.push_back(
          MatchPattern::Entry{std::to_string(idx), sub->span, sub});
      if (!Eat(",")) {
        break;
      }
    }
    const auto closing = Need(")");
    if (stopped_) {
      return nullptr;
    }
    p->span = {opening.span.m_Start, closing.span.m_End};
    if (p->arity == 0) {
      Fail("E0003", "expected a match pattern instead of '(..)'", p->span);
      return nullptr;
    }
    if (p->arity == 1 && !p->rest) {
      Fail("E0003",
           "a single-element tuple pattern is not valid (tuples have at least "
           "2 elements)",
           p->span);
      return nullptr;
    }
    return p;
  }
  if (At("{") || TypedStructPatternFollows()) {
    p->kind = MatchPattern::Kind::Struct;
    p->span.m_Start = Peek().span.m_Start;
    if (!At("{")) {
      p->struct_type = ParseType();
      if (stopped_) {
        return nullptr;
      }
    }
    const auto opening = Need("{");
    if (stopped_) {
      return nullptr;
    }
    Mark(opening, SyntaxLayout::kList);
    while (!At("}")) {
      if (Eat("..")) {
        p->rest = true;
        if (Eat(",") && !At("}")) {
          Fail("E0003", "'..' must be the last item in a struct pattern",
               Peek().span);
          return nullptr;
        }
        break;
      }
      if (At("var")) {
        Fail("E0003", "match bindings are immutable (omit `var`)", Peek().span);
        return nullptr;
      }
      const auto field = ParseIdentifier();
      if (stopped_) {
        return nullptr;
      }
      if (Eat(":")) {
        auto sub = ParseMatchPattern(out_bindings);
        if (stopped_) {
          return nullptr;
        }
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
    if (stopped_) {
      return nullptr;
    }
    p->span.m_End = closing.span.m_End;
    return p;
  }
  if (ResultPatternFollows()) {
    // `ok(p)` / `err(p)` / `ok()`: the payload is the variant's one `payload`
    // field.
    p->kind = MatchPattern::Kind::Variant;
    const auto word = Take();
    p->span.m_Start = word.span.m_Start;
    p->name = word.text;
    auto lparen = Need("(");
    if (stopped_) {
      return nullptr;
    }
    Mark(lparen, SyntaxLayout::kTight);
    if (!At(")")) {
      auto sub = ParseMatchPattern(out_bindings);
      if (stopped_) {
        return nullptr;
      }
      p->entries.push_back(MatchPattern::Entry{"payload", sub->span, sub});
    }
    auto rparen = Need(")");
    if (stopped_) {
      return nullptr;
    }
    p->span.m_End = rparen.span.m_End;
    return p;
  }
  if (At(".")) {
    // `.v` / `.v { f, f: p }`: the same payload forms as a variant arm
    // (D-C221).
    p->kind = MatchPattern::Kind::Variant;
    const auto dot = Need(".");
    if (stopped_) {
      return nullptr;
    }
    Mark(dot, SyntaxLayout::kPrefix);
    p->span.m_Start = dot.span.m_Start;
    const auto name = ParseIdentifier();
    if (stopped_) {
      return nullptr;
    }
    p->name = '.' + name.text;
    p->span.m_End = name.span.m_End;
    if (Eat("{")) {
      MarkPrevious(SyntaxLayout::kList);
      while (!At("}")) {
        const auto field = ParseIdentifier();
        if (stopped_) {
          return nullptr;
        }
        if (Eat(":")) {
          auto sub = ParseMatchPattern(out_bindings);
          if (stopped_) {
            return nullptr;
          }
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
      auto rbrace = Need("}");
      if (stopped_) {
        return nullptr;
      }
      p->span.m_End = rbrace.span.m_End;
    }
    return p;
  }
  if (At("var")) {
    Fail("E0003", "match bindings are immutable (omit `var`)", Peek().span);
    return nullptr;
  }
  const auto id = ParseIdentifier();
  if (stopped_) {
    return nullptr;
  }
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
  out.span.m_Start = Peek().span.m_Start;
  if (At("ok") || At("err")) {
    out.positional = true;
    out.variant = '.' + Take().text;
    auto lparen = Need("(");
    if (stopped_) {
      return;
    }
    Mark(lparen, SyntaxLayout::kTight);
    if (!At(")")) {
      out.fields.push_back("payload");
      if (SubPatternFollows()) {
        auto sub = ParseMatchPattern(out.bindings);
        if (stopped_) {
          return;
        }
        out.payload_patterns.push_back(std::move(sub));
      } else {
        auto b = ParseIdentifier();
        if (stopped_) {
          return;
        }
        out.bindings.push_back(b.text);
      }
    }
    Need(")");
  } else {
    auto dot = Need(".");
    if (stopped_) {
      return;
    }
    Mark(dot, SyntaxLayout::kPrefix);
    auto vname = ParseIdentifier();
    if (stopped_) {
      return;
    }
    out.variant = '.' + vname.text;
    if (Eat("{")) {
      MarkPrevious(SyntaxLayout::kList);
      bool has_sub = false;
      std::vector<std::shared_ptr<MatchPattern>> sub_pats;
      if (!At("}")) {
        do {
          const auto field = ParseIdentifier();
          if (stopped_) {
            return;
          }
          out.fields.push_back(field.text);
          if (Eat(":")) {
            if (SubPatternFollows()) {
              has_sub = true;
              auto sub = ParseMatchPattern(out.bindings);
              if (stopped_) {
                return;
              }
              sub_pats.push_back(std::move(sub));
            } else {
              auto b = ParseIdentifier();
              if (stopped_) {
                return;
              }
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
      if (stopped_) {
        return;
      }
      if (has_sub) {
        out.payload_patterns = std::move(sub_pats);
      }
    }
  }
  if (stopped_) {
    return;
  }
  out.span.m_End = tokens_[position_ - 1].span.m_End;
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
  if (stopped_) {
    return;
  }
  if (Eat("_")) {
    arm.wildcard = true;
    if (At("|")) {
      Fail("E0003", "alternative `|` patterns cannot follow `_`", Peek().span);
      return;
    }
  } else if (At("ok") || At("err") || At(".")) {
    ParseVariantArmPattern(arm);
    if (stopped_) {
      return;
    }
    if (At("|")) {
      bool dup0 = false;
      const auto base_names = SortedBindingNames(arm.bindings, dup0);
      if (dup0) {
        Fail("E0101", "duplicate binding name in `|` match pattern", arm.span);
        return;
      }
      while (Eat("|")) {
        if (!At("ok") && !At("err") && !At(".")) {
          Fail("E0003",
               "alternative `|` patterns after a variant must name `.variant`, "
               "`ok(...)`, or `err(...)`",
               Peek().span);
          return;
        }
        MatchArm::PatternAlternative alt;
        ParseVariantArmPattern(alt);
        if (stopped_) {
          return;
        }
        bool dup_alt = false;
        const auto alt_names = SortedBindingNames(alt.bindings, dup_alt);
        if (dup_alt) {
          Fail("E0101", "duplicate binding name in `|` match pattern",
               alt.span);
          return;
        }
        if (alt_names != base_names) {
          Fail("E0102", "alternative patterns in `|` must bind the same names",
               alt.span);
          return;
        }
        arm.alternatives.push_back(std::move(alt));
      }
    }
  } else if (At("(") || At("{") || TypedStructPatternFollows()) {
    arm.is_struct_pattern = true;
    arm.pattern = ParseMatchPattern(arm.bindings);
    if (stopped_) {
      return;
    }
    if (At("|")) {
      Fail("E0003",
           "alternative `|` patterns are not supported on tuple/struct patterns",
           Peek().span);
      return;
    }
  } else {
    // Integer / char literal, `a..=b` and half-open `a..b` (D-C220) range
    // patterns,
    // `|`-separated (D650).
    arm.values = ParseValuePatterns();
  }
}

E Parser::ParsePatternLiteral() {
  if (stopped_) {
    return {};
  }
  auto start = Peek().span.m_Start;
  bool negative = Eat("-");
  auto t = Take();
  if (t.kind != Token::kNumber && t.kind != Token::kChar) {
    Fail("E0003",
         "expected a pattern: `_`, `.variant`, or an integer / char literal",
         t.span);
    return {};
  }
  if (negative && t.kind == Token::kChar) {
    Fail("E0003",
         "negative char literal: a char or byte pattern cannot be negated",
         {start, t.span.m_End});
    return {};
  }
  auto value = make_expr();
  value->kind = Expr::Integer;
  value->text = t.text;
  if (t.kind == Token::kChar) {
    value->literal =
        t.text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
    size_t at = t.span.m_Start;
    uint32_t ch = 0;
    if (!TryScanCharLiteral(source_, at, ch)) {
      stopped_ = true;
      return {};
    }
    value->text = std::to_string(ch);
  }
  value->span = t.span;
  if (!negative) {
    return value;
  }
  auto unary = make_expr();
  unary->kind = Expr::Unary;
  unary->text = "-";
  unary->span = {start, t.span.m_End};
  unary->args.push_back(std::move(value));
  return unary;
}

}  // namespace Agni::syntax_internal
