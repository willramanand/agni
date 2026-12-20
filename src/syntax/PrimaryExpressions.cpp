#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::syntax_internal {

E Parser::ParseExpression(int lowest, bool named_initializer,
                          bool statement_match) {
  Guard guard(*this);
  if (!guard) {
    return {};
  }
  E left;
  auto t = Take();
  if (t.text == "fn") {
    left = ParseClosureLiteral(t);
    if (stopped_) {
      return {};
    }
    if (lowest <= 13 && At("(")) {
      Fail("E0003", "parenthesize a closure literal before calling it",
           Peek().span);
      return {};
    }
    return left;
  }
  if (t.text == "async" && (At("|") || At("||"))) {
    FailNote(
        "E0003", "expected expression", Peek().span,
        "an async closure is `async fn(x: i32): i32 => ...` (no `|x|` syntax)");
    return {};
  }
  if (t.text == "async" &&
      (At("fn") || (At("gen") && position_ + 1 < tokens_.size() &&
                    tokens_[position_ + 1].text == "fn"))) {
    left = ParseAsyncClosure(t);
    if (stopped_) {
      return {};
    }
    if (lowest <= 13 && At("(")) {
      Fail("E0003", "parenthesize a closure literal before calling it",
           Peek().span);
      return {};
    }
    return left;
  }
  if (t.text == "@" && !At("build")) {
    Fail("E0122",
         "target annotations attach to top-level imports and declarations",
         t.span);
    return {};
  }
  if (t.text == "if") {
    left = ParseIfExpression(t);  // D1107
  } else if (t.text == "match") {
    left = make_expr();
    left->kind = Expr::Match;
    auto scrut = ParseExpression(1, false);
    if (stopped_) {
      return {};
    }
    left->args.push_back(std::move(scrut));
    auto lbrace = Need("{");
    if (stopped_) {
      return {};
    }
    Mark(lbrace, SyntaxLayout::kMatch);
    while (!At("}") && Peek().kind != Token::kEnd) {
      auto arm = make_match_arm();
      arm->span.m_Start = Peek().span.m_Start;
      if (AtCondition()) {  // H5.4b gated arm
        arm->target_conditions = GatedPart("match arm");
        if (stopped_) {
          return {};
        }
      }
      ParseMatchPattern(*arm);
      if (stopped_) {
        return {};
      }
      // R8 carry: arm bindings are locals for closure capture lists (guard +
      // body).
      const size_t outer_locals = local_names_.size();
      local_names_.insert(local_names_.end(), arm->bindings.begin(),
                          arm->bindings.end());
      if (Eat("if")) {  // L8 (D649) guard
        arm->guard = ParseExpression(1, false);
        if (stopped_) {
          local_names_.resize(outer_locals);
          return {};
        }
      }
      Need("=>");
      if (stopped_) {
        local_names_.resize(outer_locals);
        return {};
      }
      if (At("{")) {
        arm->body = ParseBlock();
        Eat(",");
      } else {
        arm->expr = ParseExpression();
        Need(",");
      }
      local_names_.resize(outer_locals);
      if (stopped_) {
        return {};
      }
      arm->span.m_End = tokens_[position_ - 1].span.m_End;
      if (!arm->target_conditions.empty()) {
        condition_blocks_.push_back(
            {{}, nullptr, left.get(), arm.get(), arm->span.m_Start});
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
    if (!stopped_ && named_initializer && Eat("{")) {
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
      auto closure = ParseClosureLiteral(keyword);
      if (stopped_) {
        return {};
      }
      left->args.push_back(std::move(closure));
      left->span = {t.span.m_Start, left->args[0]->span.m_End};
      return left;
    }
    if (AsyncClosureFollows()) {
      auto closure = ParseAsyncClosure(Take());
      if (stopped_) {
        return {};
      }
      left->args.push_back(std::move(closure));
      left->span = {t.span.m_Start, left->args[0]->span.m_End};
      return left;
    }
    auto value = make_expr();
    value->text = ParsePath(&value->module_segments);
    if (stopped_) {
      return {};
    }
    value->span.m_Start = t.span.m_Start;
    if (At("<")) {
      value->type_args = ParseTypeArguments();
      if (stopped_) {
        return {};
      }
    }
    Need("{");
    if (stopped_) {
      return {};
    }
    ParseInitializer(*value);
    if (stopped_) {
      return {};
    }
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
      Fail("E0003", "empty tuple literal '()' does not exist", Peek().span);
      return {};
    }
    const auto check_named = [&] {
      if (Peek().kind == Token::kWord && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == ":") {
        FailNote("E0003", "tuple elements cannot be named",
                 tokens_[position_ + 1].span, "use a struct for named fields");
      }
    };
    check_named();
    if (stopped_) {
      return {};
    }
    auto first = ParseExpression();
    if (stopped_) {
      return {};
    }
    if (Eat(",")) {
      if (At(")")) {
        Fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
             Peek().span);
        return {};
      }
      Mark(t, SyntaxLayout::kList);
      left = make_expr();
      left->kind = Expr::Initializer;
      left->text = "$tuple";
      left->args.push_back(std::move(first));
      while (!At(")")) {
        check_named();
        if (stopped_) {
          return {};
        }
        left->args.push_back(ParseExpression());
        if (stopped_) {
          return {};
        }
        if (!Eat(",")) {
          break;
        }
      }
      Need(")");
      if (stopped_) {
        return {};
      }
      left->field_names.reserve(left->args.size());
      for (size_t i = 0; i < left->args.size(); ++i) {
        left->field_names.push_back(std::to_string(i));
      }
    } else {
      Need(")");
      if (stopped_) {
        return {};
      }
      left = std::move(first);
      left->parenthesized = true;
    }
  } else if (t.text == "[") {
    Mark(t, SyntaxLayout::kList);
    left = make_expr();
    left->kind = Expr::ArrayLiteral;
    if (!At("]")) {
      left->args.push_back(ParseExpression());
      if (stopped_) {
        return {};
      }
      if (Eat(";")) {
        left->kind = Expr::ArrayRepeat;
        AstArenaPauseGuard pause;
        left->count = to_shared_expr(ParseExpression());
      } else {
        while (Eat(",") && !At("]")) {
          left->args.push_back(ParseExpression());
          if (stopped_) {
            return {};
          }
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
      size_t at = t.span.m_Start;
      uint32_t ch = 0;
      if (!TryScanCharLiteral(source_, at, ch)) {
        stopped_ = true;
        return {};
      }
      left->text = std::to_string(ch);
    } else if (t.kind == Token::kText &&
               (t.text.front() == 'c' || t.text.front() == 'w')) {
      // R6a.9f: a C string literal (static CStr / WStr, NUL appended in
      // lowering).
      left->kind = Expr::Integer;
      left->literal =
          t.text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
      c_text_literals_ = true;
      if (!TryDecodeCText(source_, t, left->text)) {
        stopped_ = true;
        return {};
      }
    } else if (t.kind == Token::kText && t.text.front() == 'b') {
      // R6a.9g: a byte string literal, a static `Slice<u8>` like
      // `@build::embed`.
      left->kind = Expr::Integer;
      left->literal = Expr::Literal::Bytes;
      if (!TryDecodeByteText(source_, t, left->text)) {
        stopped_ = true;
        return {};
      }
    } else if (t.kind == Token::kText) {
      // A string literal: a static StringView over its decoded UTF-8 bytes (R2
      // step 3). An Integer node like char literals, so borrow analysis sees a
      // constant.
      left->kind = Expr::Integer;
      left->literal = Expr::Literal::Text;
      text_literals_ = true;
      if (!TryDecodeText(source_, t, left->text)) {
        stopped_ = true;
        return {};
      }
    } else if (t.kind == Token::kFloatNumber) {
      left->kind = Expr::Float;
    } else if (t.text == "true" || t.text == "false") {
      left->kind = Expr::Boolean;
    } else if (t.text == "null") {
      left->kind = Expr::Null;
    } else if (t.text == "try") {
      Fail("E0901", "expression feature '" + t.text + "' is not implemented",
           t.span);
      return {};
    } else if (t.kind == Token::kWord) {
      ValidateIdentifier(t);
      if (stopped_) {
        return {};
      }
      left->kind = Expr::Name;
      while (Eat("::")) {
        left->text += '.' + ParseIdentifier().text;
        if (stopped_) {
          return {};
        }
        ++left->module_segments;
      }
      if (TypeArgumentsFollow()) {
        left->type_args = ParseTypeArguments();
      }
    } else if (t.text == "|" || t.text == "||") {
      FailNote("E0003", "expected expression", t.span,
               "a closure is `fn(x: i32): i32 => x + 1` (no `|x|` syntax)");
      return {};
    } else {
      Fail("E0003", "expected expression", t.span);
      return {};
    }
  }
  if (stopped_) {
    return {};
  }
  left->span = {t.span.m_Start, tokens_[position_ - 1].span.m_End};
  TreeLimit(*left);
  if (stopped_) {
    return {};
  }
  if (statement_match && left->kind == Expr::Match &&
      std::any_of(left->arms.begin(), left->arms.end(), [](const auto& arm) {
        return static_cast<bool>(arm->body);
      })) {
    return left;
  }
  while (true) {
    if (At("::")) {
      Fail("E0003", "'::' qualifies modules; use '.' for type/value members",
           Peek().span);
      return {};
    }
    if (named_initializer && At("{") && left->kind == Expr::Name &&
        lowest <= 13) {
      Take();
      ParseInitializer(*left);
      if (stopped_) {
        return {};
      }
      continue;
    }
    if (At("(") && lowest <= 13) {
      if (left->kind == Expr::Variant) {
        Fail("E0102", "an enum variant is not callable", left->span);
        return {};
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
            if (stopped_) {
              return {};
            }
          } while (Eat(",") && !At(")"));
        }
        auto rparen = Need(")");
        if (stopped_) {
          return {};
        }
        left->span.m_End = rparen.span.m_End;
        TreeLimit(*left);
        if (stopped_) {
          return {};
        }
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
          if (stopped_) {
            return {};
          }
        } while (Eat(",") && !At(")"));
      }
      auto rparen = Need(")");
      if (stopped_) {
        return {};
      }
      left->span.m_End = rparen.span.m_End;
      TreeLimit(*left);
      if (stopped_) {
        return {};
      }
      continue;
    }
    if (At("as") && lowest <= 12) {
      Take();
      auto cast = make_expr();
      cast->kind = Expr::Cast;
      cast->span.m_Start = left->span.m_Start;
      // D591: no pointer suffix after `as` (no cast makes a pointer), so
      // `x as u64 * 2` stays a multiplication.
      {
        // Restored on a failed type too, so later `T*` still parse as pointers.
        CastTypeScope scope(*this, true);
        cast->cast_type = ParseType();
      }
      if (stopped_) {
        return {};
      }
      cast->span.m_End = tokens_[position_ - 1].span.m_End;
      cast->args.push_back(std::move(left));
      TreeLimit(*cast);
      if (stopped_) {
        return {};
      }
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
          Fail("E0003", "tuple element index must be a decimal integer",
               tok.span);
          return {};
        }
        auto member = make_expr();
        member->kind = Expr::Member;
        member->text = tok.text;
        member->span = {left->span.m_Start, tok.span.m_End};
        member->args.push_back(std::move(left));
        TreeLimit(*member);
        if (stopped_) {
          return {};
        }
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
        Fail("E0003", "invalid member access after '.'", tok.span);
        return {};
      }
      auto outer = make_expr();
      outer->kind = Expr::Member;
      outer->text = first;
      outer->span = {left->span.m_Start, tok.span.m_Start + dot};
      outer->args.push_back(std::move(left));
      TreeLimit(*outer);
      if (stopped_) {
        return {};
      }
      auto inner = make_expr();
      inner->kind = Expr::Member;
      inner->text = second;
      if (second_ident && TypeArgumentsFollow()) {
        inner->type_args = ParseTypeArguments();
        if (stopped_) {
          return {};
        }
      }
      inner->span = {outer->span.m_Start, tokens_[position_ - 1].span.m_End};
      inner->args.push_back(std::move(outer));
      TreeLimit(*inner);
      if (stopped_) {
        return {};
      }
      left = std::move(inner);
      continue;
    }
    if (At(".") && left->kind == Expr::Name) {
      Take();
      left->type_args_on_type =
          left->type_args_on_type || left->type_args != nullptr;
      auto mname = MemberName();
      if (stopped_) {
        return {};
      }
      left->text += '.' + mname.text;
      left->span.m_End = tokens_[position_ - 1].span.m_End;
      // The checker expands a local-rooted dotted name into one Member node per
      // segment, and every later pass recurses through that chain: charge it as
      // expression depth here, before any tree is built.
      ++left->tree_depth;
      if (left->tree_depth > limits_.m_Expression) {
        Fail("E0002",
             "expression tree depth exceeds the compiler's stack-derived limit "
             "of " +
                 std::to_string(limits_.m_Expression),
             left->span);
        return {};
      }
      // `S.m<T>(..)` / `value.m<T>(..)` (D468): a generic method's explicit
      // args. `Type<T>.m` keeps its args on the type.
      if (!left->type_args && TypeArgumentsFollow()) {
        left->type_args = ParseTypeArguments();
        if (stopped_) {
          return {};
        }
        left->span.m_End = tokens_[position_ - 1].span.m_End;
      }
      continue;
    }
    if (At(".") && lowest <= 13) {
      Take();
      auto member = make_expr();
      member->kind = Expr::Member;
      auto mname = MemberName();
      if (stopped_) {
        return {};
      }
      member->text = mname.text;
      // `p.f().cast<u8>()`: a generic method's explicit args after a call
      // result (H2.2a debt), same rule as the dotted-name path above.
      if (TypeArgumentsFollow()) {
        member->type_args = ParseTypeArguments();
        if (stopped_) {
          return {};
        }
      }
      member->span = {left->span.m_Start, tokens_[position_ - 1].span.m_End};
      member->args.push_back(std::move(left));
      TreeLimit(*member);
      if (stopped_) {
        return {};
      }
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
        auto start_expr = ParseExpression();
        if (stopped_) {
          return {};
        }
        index->args.push_back(std::move(start_expr));
      }
      if (At("..") || At("..=")) {
        index->range_index = true;
        const auto dots = Take();
        if (!At("]")) {
          auto end = ParseExpression();
          if (stopped_) {
            return {};
          }
          if (dots.text == "..=") {
            auto bump = Synthetic(Expr::Binary, "+", end->span);
            bump->args.push_back(std::move(end));
            bump->args.push_back(Synthetic(Expr::Integer, "1", dots.span));
            end = std::move(bump);
          }
          index->args.push_back(std::move(end));
        } else if (dots.text == "..=") {
          Fail("E0003", "an inclusive range `..=` needs an end", dots.span);
          return {};
        }
      }
      auto rbracket = Need("]");
      if (stopped_) {
        return {};
      }
      index->span = {index->args[0]->span.m_Start, rbracket.span.m_End};
      TreeLimit(*index);
      if (stopped_) {
        return {};
      }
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
    if (stopped_) {
      return {};
    }
    bool comparison = p == 7 || p == 8;
    if (comparison && !left->parenthesized && left->kind == Expr::Binary &&
        (Precedence(left->text) == 7 || Precedence(left->text) == 8)) {
      Fail("E0004", "chained comparisons require explicit boolean operations",
           op.span);
      return {};
    }
    auto binary = make_expr();
    binary->kind = Expr::Binary;
    binary->text = op.text;
    binary->span = {left->span.m_Start, right->span.m_End};
    binary->args.push_back(std::move(left));
    binary->args.push_back(std::move(right));
    TreeLimit(*binary);
    if (stopped_) {
      return {};
    }
    left = std::move(binary);
  }
  return left;
}

}  // namespace Agni::syntax_internal
