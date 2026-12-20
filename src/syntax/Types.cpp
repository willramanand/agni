#include <algorithm>
#include <cstddef>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::syntax_internal {

Type Parser::ParseTypeHead(FailsOwner owner) {
  Guard guard(*this);
  if (!guard) {
    return Type{""};
  }
  if (Eat("&")) {
    MarkPrevious(SyntaxLayout::kPrefix);
    auto form = Eat("mut") ? Type::MutableReference : Type::SharedReference;
    auto inner = ParseTypeHead(owner);
    if (stopped_) {
      return Type{""};
    }
    return Type::compose(form, std::move(inner));
  }
  if (Eat("&&")) {
    // CX-279: `&&T` / `&&mut T` in type position is two `&` (the lexer's
    // longest match makes one `&&` token): `& &T` / `& &mut T`, as Rust splits
    // it.
    MarkPrevious(SyntaxLayout::kPrefix);
    auto form = Eat("mut") ? Type::MutableReference : Type::SharedReference;
    auto inner = ParseTypeHead(owner);
    if (stopped_) {
      return Type{""};
    }
    return Type::compose(Type::SharedReference,
                         Type::compose(form, std::move(inner)));
  }
  if (Eat("own")) {
    auto inner = ParseTypeHead(owner);
    if (stopped_) {
      return Type{""};
    }
    return Type::compose(Type::Owner, std::move(inner));
  }
  // H2.1a: `const T*` qualifies the innermost pointee: the first `*` suffix is
  // const.
  const bool constant = Eat("const");
  std::optional<Token> constant_token;
  if (constant) {
    constant_token = tokens_[position_ - 1];
  }
  bool pending_const = constant;
  bool outer_const =
      false;  // the outermost suffix is the spelled `const` pointer
  auto result = ParseTypeAtom(owner);
  if (stopped_) {
    return Type{""};
  }
  // Postfix array / pointer suffixes apply left to right: `T[2][3]` is three
  // `T[2]` arrays, `T[4]*` a pointer to an array, `T*[4]` an array of pointers.
  // Each suffix is one nesting level for the shared limit: later passes recurse
  // per level.
  std::deque<Guard> suffix_levels;
  while (At("[") || ((At("*") || At("*=")) && !in_cast_type_)) {
    if (!suffix_levels.emplace_back(*this)) {
      return Type{""};
    }
    if (At("*=")) {
      // `let q:i32*=p;`: the lexer formed `*=`; take the `*` and leave `=`.
      SplitFirst(SyntaxLayout::kSuffix);
      result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                             std::move(result));
      outer_const = pending_const;
      pending_const = false;
      break;
    }
    if (At("*")) {
      Mark(Take(), SyntaxLayout::kSuffix);
      result = Type::compose(pending_const ? Type::ConstPointer : Type::Pointer,
                             std::move(result));
      outer_const = pending_const;
      pending_const = false;
      continue;
    }
    outer_const = false;
    auto opening = Take();
    Mark(opening, SyntaxLayout::kTight);
    if (At("]")) {
      Fail("E0102", "unsized arrays exist only behind views; write Slice<T>",
           opening.span);
      return Type{""};
    }
    // The length is a constant expression folded during type resolution; keep
    // its spelling for display before resolution.
    const size_t first = position_;
    std::shared_ptr<const Expr> length;
    {
      AstArenaPauseGuard pause;
      length = to_shared_expr(ParseExpression());
    }
    if (stopped_) {
      return Type{""};
    }
    std::string text;
    for (size_t i = first; i < position_; ++i) {
      const auto& piece = tokens_[i].text;
      if (i > first && piece != ")" && piece != "::" &&
          tokens_[i - 1].text != "(" && tokens_[i - 1].text != "::") {
        text += ' ';
      }
      text += piece;
    }
    Need("]");
    if (stopped_) {
      return Type{""};
    }
    result = Type::array(std::move(result), 0, text);
    result.length_expr = std::move(length);
  }
  if (pending_const) {
    Fail("E0003", "'const' in a type qualifies a raw pointee; write 'const T*'",
         constant_token->span);
    return Type{""};
  }
  spelled_const_pointer_ = outer_const;
  return result;
}

std::shared_ptr<const TypeArguments> Parser::ParseTypeArguments() {
  Guard guard(*this);
  if (!guard) {
    return nullptr;
  }
  auto langle = Need("<");
  if (stopped_) {
    return nullptr;
  }
  Mark(langle, SyntaxLayout::kAngleOpen);
  if (At(">")) {
    Fail("E0003", "a type argument list needs at least one argument",
         Peek().span);
    return nullptr;
  }
  TypeArguments arguments;
  do {
    TypeArgument argument;
    argument.span.m_Start = Peek().span.m_Start;
    if (Peek().kind == Token::kNumber || Peek().kind == Token::kChar ||
        At("-")) {
      if (At("-")) {
        Mark(Peek(), SyntaxLayout::kPrefix);
      }
      {
        AstArenaPauseGuard pause;
        argument.value = to_shared_expr(ParsePatternLiteral());
      }
    } else {
      argument.type = ParseType();
    }
    if (stopped_) {
      return nullptr;
    }
    argument.span.m_End = tokens_[position_ - 1].span.m_End;
    arguments.push_back(std::move(argument));
  } while (Eat(",") && !At(">"));
  CloseAngle();
  if (stopped_) {
    return nullptr;
  }
  return std::make_shared<const TypeArguments>(std::move(arguments));
}

std::vector<GenericParam> Parser::ParseGenericParams() {
  std::vector<GenericParam> params;
  if (!At("<")) {
    return params;
  }
  Guard guard(*this);
  if (!guard) {
    return params;
  }
  Mark(Take(), SyntaxLayout::kAngleOpen);
  if (At(">")) {
    Fail("E0003", "a generic parameter list needs at least one parameter",
         Peek().span);
    return params;
  }
  // R4d d5: a later parameter's bound may name an earlier one's associated type
  // (`<I: Iterator, F: Fn(I.Item): bool>`); the caller sets the final list
  // after.
  const auto outer_names = type_parameter_names_;
  do {
    GenericParam param;
    // D-C216: `<linear T>` admits linear arguments (a prefix, not a bound).
    // `linear` followed by a name is the prefix; a lone `linear` is a parameter
    // named linear.
    if (At("linear") && !type_remainder_ && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].kind == Token::kWord) {
      Take();
      param.linear = true;
    }
    // DF.3a (D122): `<ref T>` admits borrowed arguments; `<linear ref T>` both
    // (the order of `linear ref struct`). Same rule: a lone `ref` is a
    // parameter named ref.
    if (At("ref") && !type_remainder_ && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].kind == Token::kWord) {
      Take();
      param.ref = true;
    }
    if ((param.linear || param.ref) && At("const")) {
      Fail("E0003",
           param.ref ? "`ref` does not apply to const parameters"
                     : "`linear` does not apply to const parameters",
           Peek().span);
      return {};
    }
    const bool constant = !param.linear && !param.ref && Eat("const");
    auto name = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    param.name = name.text;
    param.span = name.span;
    type_parameter_names_.push_back(param.name);
    if (constant) {
      Need(":");
      param.const_type = ParseType();
      if (stopped_) {
        return {};
      }
    } else if (Eat(":")) {
      do {
        param.bounds.push_back(ParsePath());
        if (stopped_) {
          return {};
        }
        const auto& bound = param.bounds.back();
        if (FnInterfaceName(bound) && At("(")) {
          // R4d d3 slice 2 (spec grammar fn_interface): `Fn(A, B): R`.
          Mark(Take(), SyntaxLayout::kList);
          std::vector<Type> inputs;
          if (!At(")")) {
            do {
              inputs.push_back(ParseType());
              if (stopped_) {
                return {};
              }
            } while (Eat(",") && !At(")"));
          }
          Need(")");
          auto result = ParseCallableResult(FailsOwner::kCallable);
          if (stopped_) {
            return {};
          }
          bool lending = false;
          if (Eat("from")) {
            const auto src = ParseIdentifier();
            if (stopped_) {
              return {};
            }
            if (src.text != "self") {
              FailRule(diagnostic_rules::borrow_invalid_input, src.span,
                       "a callable bound 'from' clause only names `self`",
                       "declare-source",
                       "Write `from self` to tie the returned borrow to the "
                       "callable.");
              return {};
            }
            lending = true;
          }
          param.fn_bound = Type::function_pointer(std::move(inputs),
                                                  std::move(result), false);
          param.fn_bound_lending = lending;
          param.bound_args.push_back(nullptr);
          continue;
        }
        // c7 slice 5 (D737): `T: ops::Mul<f32>` writes interface args.
        param.bound_args.push_back(At("<") ? ParseTypeArguments() : nullptr);
        if (stopped_) {
          return {};
        }
      } while (Eat("+"));
    }
    // R4c c7: `Rhs = Self` default (spec grammar generic_param); interfaces
    // only.
    if (!constant && Eat("=")) {
      param.default_type = ParseType();
      if (stopped_) {
        return {};
      }
    }
    params.push_back(std::move(param));
  } while (Eat(",") && !At(">"));
  type_parameter_names_ = outer_names;
  CloseAngle();
  if (stopped_) {
    return {};
  }
  return params;
}

bool Parser::TypeArgumentsFollow() const {
  if (type_remainder_ || !At("<")) {
    return false;
  }
  if (verdicts_.empty()) {
    verdicts_.assign(tokens_.size(), 0);
  }
  if (!verdicts_[position_]) {
    ScanTypeArguments(position_);
  }
  return verdicts_[position_] == 1;
}

void Parser::ScanTypeArguments(size_t from) const {
  struct Open {
    size_t at;
    long long height, parens;
  };
  std::deque<Open> open;
  long long height = 0, parens = 0;
  auto fail_all = [&] {
    for (const auto& o : open) {
      verdicts_[o.at] = 2;
    }
    open.clear();
  };
  for (size_t i = from; i < tokens_.size(); ++i) {
    const auto& t = tokens_[i];
    const auto& x = t.text;
    const auto& before = i > from ? tokens_[i - 1].text : std::string();
    // The catch-all `else` below fails the same way but must stay last (it
    // tests what the earlier branches did not match), so the two cannot merge.
    // NOLINTNEXTLINE(bugprone-branch-clone)
    if (t.kind == Token::kEnd) {
      fail_all();
    } else if (x == "<") {
      open.push_back({i, height, parens});
      ++height;
    } else if (!x.empty() && x.front() == '>') {
      // `>>` closes two lists; `>=` / `>>=` never end a type-argument list.
      if (x.find_first_not_of('>') != std::string::npos) {
        fail_all();
      } else {
        // A `>` inside parentheses opened after a candidate ends that
        // candidate.
        while (!open.empty() && open.front().parens < parens) {
          verdicts_[open.front().at] = 2;
          open.pop_front();
        }
        height -= static_cast<long long>(x.size());
        while (!open.empty() && open.back().height >= height) {
          const auto& o = open.back();
          bool closes = o.height == height;
          if (closes) {
            const auto& next = tokens_[i + 1].text;
            // D-C369 (H6.1b): `f<u32>` as a value ends at `;` `,` `)` `]`
            // (no comparison does: `a < b > ;` is no expression).
            closes = next == "(" || next == "." || next == "::" ||
                     next == "{" || next == ";" || next == "," || next == ")" ||
                     next == "]";
          }
          verdicts_[o.at] = closes ? 1 : 2;
          open.pop_back();
        }
      }
    } else if (x == "(") {
      // Only a parenthesized type: never a call such as `f(b)`.
      // R4d d2: `fn(` opens a function pointer type's parameters.
      // L2.1: `: (` opens a tuple return type (`fn(): (i32, i32)`).
      // Only `own Fn(..)` is unambiguous. Even `&Fn(x)` can be a borrowed
      // call between two comparisons: `f(a < b, &Fn(x), c > (d))`.
      const bool owned_callback = i >= from + 2 &&
                                  tokens_[i - 2].text == "own" &&
                                  FnInterfaceName(before);
      if (before != "<" && before != "," && before != "(" && before != "&" &&
          before != "mut" && before != "own" && before != "fn" &&
          before != ":" && before != "fails" && !owned_callback) {
        fail_all();
      } else {
        ++parens;
      }
    } else if (x == ")") {
      // A `)` that closes nothing opened after a candidate ends that candidate.
      while (!open.empty() && open.back().parens >= parens) {
        verdicts_[open.back().at] = 2;
        open.pop_back();
      }
      --parens;
    } else if (x == "-") {
      if ((before != "<" && before != ",") ||
          tokens_[i + 1].kind != Token::kNumber) {
        fail_all();
      }
    } else if (x == "*") {
      // H2.3a: a postfix pointer (`size_of<u8*>()`, `T*?`), never `b * c`: the
      // next token must end or continue a type, not start an operand.
      const auto& next = tokens_[i + 1].text;
      if (!(next == ">" || next == ">>" || next == "," || next == "*" ||
            next == "?" || next == "[" || next == ")" || next == "fails")) {
        fail_all();
      }
    } else if (t.kind == Token::kWord) {
      const bool pointee =
          x == "const" && (before == "<" || before == "," || before == "(" ||
                           before == ":" || before == "fails");
      // R4d d2: `fn(A): R` in a type argument (`size_of<fn(i32): i32>()`).
      // H9.2: `extern C fn(A): R` too (`lib.symbol<extern C fn(c_int):
      // c_int>(..)`).
      const bool type_start = before == "<" || before == "," || before == "(" ||
                              before == "&" || before == ":" ||
                              before == "fails";
      const bool c_function = i >= 2 && Agni::ParseAbi(before) &&
                              tokens_[i - 2].text == "extern";  // H6.1: any ABI
      const bool function_type =
          x == "fn" && tokens_[i + 1].text == "(" && (type_start || c_function);
      const bool extern_type =
          x == "extern" && Agni::ParseAbi(tokens_[i + 1].text) && type_start;
      if (ReservedWord(x) && x != "mut" && x != "own" && x != "fails" &&
          !pointee && !function_type && !extern_type) {
        fail_all();
      }
    } else if ((x == ":" && before == ")" && parens >= 0) ||
               (x == "..." && parens > 0 && (before == "," || before == "(")) ||
               (x == "." && tokens_[i + 1].kind == Token::kWord &&
                ((before == "Self" ||
                  std::ranges::find(type_parameter_names_, before) !=
                      type_parameter_names_.end()) ||
                 (tokens_[i + 1].text == "Op" && i >= from + 3 &&
                  tokens_[i - 1].kind == Token::kWord &&
                  tokens_[i - 2].text == "." &&
                  (tokens_[i - 3].text == "Self" ||
                   std::ranges::find(type_parameter_names_,
                                     tokens_[i - 3].text) !=
                       type_parameter_names_.end()))))) {
      // R4d d2: a function pointer type's `): R` result. H9.2: a C variadic
      // pointer type's `...` (`extern C fn(A, ...)`). RF2.d.6 (F-045): `B.Cl`
      // an associated type of a type parameter (`ArrayList<B.Cl?>.new()`).
      // L10.10 (D1138): `H.m.Op` / `Self.m.Op` async operation associated type.
    } else if (t.kind != Token::kNumber && t.kind != Token::kChar &&
               x != "::" && x != "," && x != "&" && x != "?" && x != "[" &&
               x != "]") {
      fail_all();
    }
    if (open.empty()) {
      scanned_ += i - from + 1;
      return;
    }
  }
  fail_all();
  scanned_ += tokens_.size() - from;
}

Agni::Abi Parser::AbiWord(const std::string& keyword, const Token& word) {
  if (word.kind == Token::kWord) {
    if (const auto abi = Agni::ParseAbi(word.text)) {
      return *abi;
    }
    if (word.text == "stdcall" || word.text == "fastcall" ||
        word.text == "thiscall" || word.text == "cdecl") {
      const std::string note =
          "`" + word.text +
          "` is a 32-bit x86 convention; on x86-64 this is C: "
          "write `" +
          keyword + " C`";
      FailNote("E0608", "unsupported calling convention '" + word.text + "'",
               word.span, note.c_str());
      return Agni::Abi::C;
    }
    if (word.text == "interrupt") {
      Fail("E0608", "calling convention 'interrupt' is not implemented yet",
           word.span);
      return Agni::Abi::C;
    }
  }
  Fail("E0608",
       "unsupported calling convention '" + word.text +
           "'; known: C, sysv64, win64, efiapi, vectorcall",
       word.span);
  return Agni::Abi::C;
}

Type Parser::ParseCallableResult(FailsOwner owner) {
  if (stopped_ || !Eat(":")) {
    return Type{"void"};
  }
  auto result = ParseType(FailsOwner::kEnclosing);
  if (stopped_) {
    return Type{""};
  }
  if (owner == FailsOwner::kCallable && Eat("fails")) {
    auto error = ParseType();
    if (stopped_) {
      return Type{""};
    }
    result = Type::result(std::move(result), std::move(error));
  }
  return result;
}

Type Parser::ParseTypeAtom(FailsOwner owner) {
  if (stopped_) {
    return Type{""};
  }
  if (Eat("(")) {
    // D591: `x as (u8*)` parses the pointer suffix; the checker refuses the
    // cast.
    CastTypeScope scope(*this, false);
    if (At(")")) {
      Fail("E0003", "empty tuple type '()' does not exist; use 'void'",
           Peek().span);
      return Type{""};
    }
    const auto reject_named_element = [&] {
      if (Peek().kind == Token::kWord && !ReservedWord(Peek().text) &&
          position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == ":") {
        FailNote("E0003", "tuple elements cannot be named", Peek().span,
                 "use a struct for named fields");
      }
    };
    reject_named_element();
    if (stopped_) {
      return Type{""};
    }
    auto first = ParseType();
    if (stopped_) {
      return Type{""};
    }
    if (Eat(",")) {
      if (At(")")) {
        Fail("E0003", "tuples require at least 2 elements (no 1-tuples)",
             Peek().span);
        return Type{""};
      }
      std::vector<Type> elements;
      elements.push_back(std::move(first));
      while (!At(")")) {
        reject_named_element();
        if (stopped_) {
          return Type{""};
        }
        elements.push_back(ParseType());
        if (stopped_) {
          return Type{""};
        }
        if (!Eat(",")) {
          break;
        }
      }
      Need(")");
      if (stopped_) {
        return Type{""};
      }
      return Type::tuple(std::move(elements));
    }
    Need(")");
    if (stopped_) {
      return Type{""};
    }
    return first;
  }
  bool c_abi = false;
  Agni::Abi abi = Agni::Abi::C;
  if (At("extern")) {
    // R6a.7: `extern C fn(A): R`, a C-convention code pointer; H6.1: any ABI
    // name.
    Take();
    abi = AbiWord("extern", Take());
    if (stopped_) {
      return Type{""};
    }
    if (!At("fn")) {
      Fail("E0003",
           std::string("expected 'fn' after 'extern ") + Agni::AbiName(abi) +
               "' in a type",
           Peek().span);
      return Type{""};
    }
    c_abi = true;
  }
  if (At("fn")) {
    // R4d d2 (spec 11 Function pointers): `fn(A, B): R`; the result binds the
    // rest of the type (`fn(): i32?` returns `i32?`): parenthesize to suffix
    // the pointer.
    Take();
    auto lparen = Need("(");
    if (stopped_) {
      return Type{""};
    }
    Mark(lparen, SyntaxLayout::kList);
    std::vector<Type> params;
    bool variadic = false;
    if (!At(")")) {
      do {
        if (At("...")) {
          // H9.1a (D-C78): `extern C fn(A, ...)`, call-only (dlsym'd
          // variadics).
          const auto dots = Take();
          if (!c_abi || abi != Agni::Abi::C) {
            Fail("E0871",
                 "`...` is only allowed in an `extern C fn(..)` pointer type",
                 dots.span);
            return Type{""};
          }
          if (!At(")")) {
            Fail("E0871", "`...` must be the last parameter", Peek().span);
            return Type{""};
          }
          variadic = true;
          break;
        }
        params.push_back(ParseType());
        if (stopped_) {
          return Type{""};
        }
      } while (Eat(",") && !At(")"));
    }
    Need(")");
    if (stopped_) {
      return Type{""};
    }
    if (At("[") || At("?") || At("*")) {
      // D743: a suffix after `fn(..)` never applies to the pointer itself, with
      // or without a result (`fn(): i32[2]` returns `i32[2]`).
      Fail("E0003",
           "parenthesize a function pointer type before a suffix: write "
           "'(fn(..))[N]'",
           Peek().span);
      return Type{""};
    }
    auto res = ParseCallableResult(owner);
    if (stopped_) {
      return Type{""};
    }
    return Type::function_pointer(std::move(params), std::move(res), c_abi,
                                  variadic, abi);
  }
  const auto path_start = Peek().span.m_Start;
  if (FnInterfaceName(Peek().text) && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "(") {
    // R4d d3 slice 3 (D748): `Fn(A): R` as a type (the referent of `&Fn(A):
    // R`).
    const std::string kind = Take().text;
    auto lparen = Need("(");
    if (stopped_) {
      return Type{""};
    }
    Mark(lparen, SyntaxLayout::kList);
    std::vector<Type> params;
    if (!At(")")) {
      do {
        params.push_back(ParseType());
        if (stopped_) {
          return Type{""};
        }
      } while (Eat(",") && !At(")"));
    }
    Need(")");
    Type res = ParseCallableResult(owner);
    if (stopped_) {
      return Type{""};
    }
    bool transfer = false;
    if (Eat("+")) {
      const Span plus_span = tokens_[position_ - 1].span;
      const std::string marker = ParsePath();
      if (stopped_) {
        return Type{""};
      }
      if (marker != "Transfer") {
        Fail("E0102", "expected 'Transfer' after '+' in callable type",
             plus_span);
        return Type{""};
      }
      transfer = true;
    }
    return Type::fn_interface_type(kind, std::move(params), std::move(res),
                                   transfer);
  }
  size_t qualifiers = 0;
  auto name = ParsePath(&qualifiers);
  if (stopped_) {
    return Type{""};
  }
  if (layout_) {
    layout_->type_paths.push_back(
        {path_start, tokens_[position_ - 1].span.m_End});
  }
  // R4c c2 (spec 11): `Self.Name` (or `T.Name` for a type parameter) names an
  // associated type. Stop before `.{` so `self: &mut T.{...}` leaves `.{` for
  // the receiver-view parser. L10.10 (D1138): `<H: Handler>` async method
  // operation associated type `H.m.Op` / `Self.m.Op`.
  const bool rv_brace = At(".") && position_ + 1 < tokens_.size() &&
                        tokens_[position_ + 1].text == "{";
  if (!rv_brace && At(".") && qualifiers == 0 &&
      (name == "Self" || std::ranges::find(type_parameter_names_, name) !=
                             type_parameter_names_.end())) {
    Take();
    name += '.' + ParseIdentifier().text;
    if (stopped_) {
      return Type{""};
    }
    if (At(".") && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].text == "Op") {
      Take();
      name += '.' + ParseIdentifier().text;
      if (stopped_) {
        return Type{""};
      }
    }
  }
  if (At(".") && !(At(".") && position_ + 1 < tokens_.size() &&
                   tokens_[position_ + 1].text == "{")) {
    Fail("E0003", "module-qualified types use '::', not '.'", Peek().span);
    return Type{""};
  }
  if (name == "Result") {
    auto langle = Need("<");
    if (stopped_) {
      return Type{""};
    }
    Mark(langle, SyntaxLayout::kAngleOpen);
    auto value = ParseType();
    Need(",");
    auto error = ParseType();
    CloseAngle();
    if (stopped_) {
      return Type{""};
    }
    return Type::result(std::move(value), std::move(error));
  }
  if (name == "Slice" || name == "SliceMut") {
    // Compiler-known views: internally a shared or mutable reference to an
    // unsized array.
    auto langle = Need("<");
    if (stopped_) {
      return Type{""};
    }
    Mark(langle, SyntaxLayout::kAngleOpen);
    auto element = ParseType();
    CloseAngle();
    if (stopped_) {
      return Type{""};
    }
    return Type::compose(
        name == "Slice" ? Type::SharedReference : Type::MutableReference,
        Type::array(std::move(element), Type::unsized));
  }
  Type result{name};
  if (At("<")) {
    result.args = ParseTypeArguments();
    if (stopped_) {
      return Type{""};
    }
  }
  return result;
}

Type Parser::ParseType(FailsOwner owner) {
  Guard guard(*this);
  if (!guard) {
    return Type{""};
  }
  auto result = ParseTypeHead(owner);
  if (stopped_) {
    return Type{""};
  }
  if (spelled_const_pointer_ && At("?")) {
    Fail("E0003",
         "parenthesize a const pointer before '?': write '(const T*)?'",
         Peek().span);
    return Type{""};
  }
  if (Eat("?")) {
    MarkPrevious(SyntaxLayout::kSuffix);
    result = Type::compose(Type::Optional, std::move(result));
  }
  if (At("?") || At("??")) {
    Fail("E0003", "repeated optional suffixes are forbidden", Peek().span);
    return Type{""};
  }
  if ((At("*") && !in_cast_type_) || At("[")) {
    Fail("E0003",
         "parenthesize an optional before applying a pointer or array suffix",
         Peek().span);
    return Type{""};
  }
  if (At("<")) {
    Fail("E0901", "generic types are not implemented", Peek().span);
    return Type{""};
  }
  return result;
}

void Parser::ParseSignature(Function& f) {
  if (stopped_) {
    return;
  }
  std::string sealed_owner_name;
  const std::vector<std::string>* implicit_owner_names = nullptr;
  if (!f.closure) {
    std::string owner =
        f.name.starts_with("$drop.") ? f.name.substr(6) : f.name;
    const auto dot = owner.find('.');
    owner = dot == std::string::npos ? std::string() : owner.substr(0, dot);
    if (!owner.empty()) {
      implicit_owner_names = OwnerParams(owner);
      if (!implicit_owner_names && !f.conformance_statement &&
          !f.conformance_qualifier && f.destructor_target.empty() &&
          (owner == "Slice" || owner == "SliceMut" || owner == "Option" ||
           owner == "Result")) {
        sealed_owner_name = owner;
      }
    }
  }
  // Closure annotations are inside the enclosing type scope, including
  // projections.
  if (!f.closure) {
    type_parameter_names_.clear();
  }
  if (implicit_owner_names) {
    type_parameter_names_.insert(type_parameter_names_.end(),
                                 implicit_owner_names->begin(),
                                 implicit_owner_names->end());
  } else if (!sealed_owner_name.empty()) {
    type_parameter_names_.push_back("T");
    if (sealed_owner_name == "Result") {
      type_parameter_names_.push_back("E");
    }
  }
  f.generics = ParseGenericParams();
  if (stopped_) {
    return;
  }
  enclosing_generics_.clear();
  if (!sealed_owner_name.empty()) {
    if (!f.owner_bounds.empty()) {
      enclosing_generics_ = f.owner_bounds;
    } else {
      GenericParam t;
      t.name = "T";
      t.span = f.span;
      enclosing_generics_.push_back(std::move(t));
      if (sealed_owner_name == "Result") {
        GenericParam e;
        e.name = "E";
        e.span = f.span;
        enclosing_generics_.push_back(std::move(e));
      }
    }
  }
  enclosing_generics_.insert(enclosing_generics_.end(), f.generics.begin(),
                             f.generics.end());
  if (!f.closure) {
    type_parameter_names_.clear();
  }
  for (const auto& g : f.generics) {
    type_parameter_names_.push_back(g.name);
  }
  // RF2.d.2 (F-030): a method's implicit owner params (`fn Core.get(..):
  // &B.Device`).
  if (implicit_owner_names) {
    type_parameter_names_.insert(type_parameter_names_.end(),
                                 implicit_owner_names->begin(),
                                 implicit_owner_names->end());
  } else if (!sealed_owner_name.empty()) {
    type_parameter_names_.push_back("T");
    if (sealed_owner_name == "Result") {
      type_parameter_names_.push_back("E");
    }
  }
  auto lparen = Need("(");
  if (stopped_) {
    return;
  }
  Mark(lparen, SyntaxLayout::kList);
  if (!At(")")) {
    do {
      if (At("...")) {
        // H9.1a (spec 14, D-C65): `...` ends an `extern C fn` import's
        // parameters; Agni defines no variadic C functions (va_list deferred,
        // E0871).
        const auto dots = Take();
        if (f.c_abi != Function::CAbi::Extern) {
          Fail("E0871",
               "`...` is only allowed on an `extern C fn` import (Agni defines "
               "no C variadic functions; take a `params name: Slice<T>` or a "
               "`Slice` parameter instead)",
               dots.span);
          return;
        }
        f.c_variadic = true;
        if (!At(")")) {
          Fail("E0871", "`...` must be the last parameter", Peek().span);
          return;
        }
        break;
      }
      // R5.8a (D615): `params` is contextual: a keyword only before a parameter
      // name.
      const bool variadic = At("params") && position_ + 1 < tokens_.size() &&
                            !type_remainder_ &&
                            tokens_[position_ + 1].kind == Token::kWord &&
                            !ReservedWord(tokens_[position_ + 1].text);
      if (!f.parameters.empty() && f.parameters.back().params) {
        Fail("E0124", "a `params` parameter must be the last parameter",
             f.parameters.back().span);
        return;
      }
      if (variadic) {
        Take();
      }
      // L10.4: `pin` is contextual before `var` or a parameter name (`pin
      // self`, `pin slot`, `pin var slot`, `var pin slot`); a bare `pin: T` /
      // `var pin: T` keeps `pin` as a valid parameter identifier.
      auto is_pin_mod_start = [&](bool allow_var) -> bool {
        if (!At("pin") || type_remainder_ || position_ + 1 >= tokens_.size()) {
          return false;
        }
        const auto& next = tokens_[position_ + 1];
        if (next.kind == Token::kWord && !ReservedWord(next.text)) {
          return true;
        }
        if (allow_var && next.text == "var" && position_ + 2 < tokens_.size() &&
            tokens_[position_ + 2].kind == Token::kWord &&
            !ReservedWord(tokens_[position_ + 2].text)) {
          return true;
        }
        return false;
      };
      bool pinning = false;
      std::optional<Span> pin_span;
      if (is_pin_mod_start(true)) {
        pinning = true;
        pin_span = Take().span;
        if (is_pin_mod_start(true)) {
          const Token dup = Take();
          Fail("E0003", "duplicate `pin` parameter modifier", dup.span);
          return;
        }
      }
      bool mut = Eat("var");
      if (At("pin") && !type_remainder_ && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].kind == Token::kWord &&
          !ReservedWord(tokens_[position_ + 1].text)) {
        const Token tok = Take();
        if (pinning) {
          Fail("E0003", "duplicate `pin` parameter modifier", tok.span);
          return;
        }
        pinning = true;
        pin_span = tok.span;
        if (is_pin_mod_start(false)) {
          const Token dup = Take();
          Fail("E0003", "duplicate `pin` parameter modifier", dup.span);
          return;
        }
      }
      if (pinning && At("params") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].kind == Token::kWord &&
          !ReservedWord(tokens_[position_ + 1].text)) {
        Fail("E0003", "`pin` cannot be combined with `params`", Peek().span);
        return;
      }
      auto name = ParseIdentifier();
      if (stopped_) {
        return;
      }
      Type ty{""};
      if (f.closure && !At(":")) {
        // L7.3: closure parameter type may be omitted and filled from immediate
        // context in the checker.
      } else {
        Need(":");
        ty = ParseType();
        if (stopped_) {
          return;
        }
      }
      if (!f.closure && f.c_abi == Function::CAbi::None && ty.fn_interface()) {
        // L7.3 (D4.1): bare `f: FnMut(A): R` / `Fn` / `FnOnce` desugars to an
        // anonymous callable generic bound appended after explicit type params.
        GenericParam gp;
        gp.name = "$Fn" + std::to_string(f.generics.size());
        gp.span = name.span;
        std::string kind = ty.name.str();
        if (const auto paren = kind.find('('); paren != std::string::npos) {
          kind.resize(paren);
        }
        gp.bounds.push_back(std::move(kind));
        gp.bound_args.push_back(nullptr);
        gp.fn_bound = Type::function_pointer(*ty.params, *ty.element, false);
        if (Eat("from")) {
          const auto src = ParseIdentifier();
          if (stopped_) {
            return;
          }
          if (src.text != "self") {
            FailRule(diagnostic_rules::borrow_invalid_input, src.span,
                     "a callable bound 'from' clause only names `self`",
                     "declare-source",
                     "Write `from self` to tie the returned borrow to the "
                     "callable.");
            return;
          }
          gp.fn_bound_lending = true;
        }
        f.generics.push_back(std::move(gp));
        enclosing_generics_.push_back(f.generics.back());
        type_parameter_names_.push_back(f.generics.back().name);
        ty = Type{f.generics.back().name};
      }
      if (!ty.name.empty() && At(".") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == "{") {
        if (!f.parameters.empty() || name.text != "self") {
          Fail("E0102",
               "a field-scoped receiver view `.{..}` is only allowed on the "
               "`self` parameter",
               Peek().span);
          return;
        }
        if (!ty.reference()) {
          Fail("E0201",
               "a field-scoped receiver view `.{..}` requires `self: &T` or "
               "`self: &mut T`",
               Peek().span);
          return;
        }
        if (f.receiver_view_written) {
          Fail("E0003", "duplicate receiver view", Peek().span);
          return;
        }
        const size_t rv_start = Take().span.m_Start;  // '.'
        const Token open = Need("{");
        if (stopped_) {
          return;
        }
        Mark(open, SyntaxLayout::kList);
        f.receiver_view_written = true;
        f.receiver_view_span = {rv_start, open.span.m_End};
        if (!At("}")) {
          do {
            bool explicit_shared = false;
            bool explicit_mut = false;
            if (Eat("&")) {
              MarkPrevious(SyntaxLayout::kPrefix);
              explicit_shared = true;
            } else if (Eat("mut")) {
              explicit_mut = true;
            }
            if (ty.form == Type::SharedReference && explicit_mut) {
              Fail("E0201",
                   "cannot request exclusive field access in a shared "
                   "'&T.{...}' receiver view",
                   tokens_[position_ - 1].span);
              return;
            }
            std::string entry =
                (ty.form == Type::MutableReference && !explicit_shared) ? "mut:"
                                                                        : "&:";
            entry += ParseIdentifier().text;
            if (stopped_) {
              return;
            }
            while (Eat(".")) {
              entry += '.';
              entry += ParseIdentifier().text;
              if (stopped_) {
                return;
              }
            }
            f.receiver_view_entries.push_back(std::move(entry));
          } while (Eat(",") && !At("}"));
        }
        const Token close = Need("}");
        if (stopped_) {
          return;
        }
        f.receiver_view_span.m_End = close.span.m_End;
      }
      if (variadic && !(ty.slice() && ty.form == Type::SharedReference)) {
        Fail("E0124",
             ty.slice() ? "a `params` parameter cannot be `SliceMut<T>` (the "
                          "caller's temp array is invisible; take an explicit "
                          "`SliceMut<T>` parameter)"
                        : "a `params` parameter must have type `Slice<T>`",
             name.span);
        return;
      }
      if (pinning) {
        if (variadic) {
          Fail("E0003", "`pin` cannot be combined with `params`", *pin_span);
          return;
        }
        if (f.c_abi != Function::CAbi::None) {
          Fail("E0003",
               "`pin` parameters are not supported on foreign ABI functions",
               *pin_span);
          return;
        }
        if (!ty.name.empty() && ty.form != Type::MutableReference) {
          Fail("E0211",
               "`pin` is only allowed on `&mut` parameters (for example `pin "
               "self: "
               "&mut Self`)",
               *pin_span);
          return;
        }
      }
      Parameter parsed_param;
      parsed_param.name = name.text;
      parsed_param.type = ty;
      parsed_param.span = name.span;
      parsed_param.mutable_binding = mut;
      parsed_param.params = variadic;
      parsed_param.pinning = pinning;
      f.parameters.push_back(std::move(parsed_param));
    } while (Eat(",") && !At(")"));
  }
  Need(")");
  if (stopped_) {
    return;
  }
  if (!f.destructor_target.empty() && (At(":") || At("fails"))) {
    Fail("E0210", "a destructor has an implicit void result and cannot fail",
         Peek().span);
    return;
  }
  f.infer_closure_result = f.closure && At("=>");
  const bool had_explicit_result = Eat(":");
  if (had_explicit_result) {
    f.result = ParseType(FailsOwner::kEnclosing);
    if (stopped_) {
      return;
    }
  }
  if (At("fails")) {
    Take();
    auto err = ParseType();
    if (stopped_) {
      return;
    }
    f.result = Type::result(std::move(f.result), std::move(err));
  } else if (f.closure && !had_explicit_result && !f.infer_closure_result) {
    // L7.3: `{ ... }` closure without `: R` may fill return type from immediate
    // context, defaulting to `void` when no concrete return type is supplied.
    f.result = Type{""};
  }
  if (Eat("from")) {
    if (!f.destructor_target.empty()) {
      Fail("E0210", "a destructor cannot declare a returned-borrow source",
           f.span);
      return;
    }
    f.borrow_from = ParseIdentifier().text;
    if (stopped_) {
      return;
    }
    // R4b b7: `from self.text` names a field path of a ref struct input.
    while (Eat(".")) {
      f.borrow_from_fields.push_back(ParseIdentifier().text);
      if (stopped_) {
        return;
      }
    }
    // R4-14 (D949): `from a, b` = the union of the listed inputs' loans.
    while (Eat(",")) {
      f.borrow_from_more.push_back(ParseIdentifier().text);
      if (stopped_) {
        return;
      }
      if (!f.borrow_from_fields.empty() || At(".")) {
        FailRule(diagnostic_rules::borrow_mixed_source_path, f.span,
                 "a 'from' field path requires a single source",
                 "declare-source",
                 "Name one field path or list whole borrowed inputs.",
                 f.borrow_from);
        return;
      }
    }
  }
}

AssociatedType Parser::ParseAssociatedType(bool defined) {
  AssociatedType a;
  auto name = ParseIdentifier();
  if (stopped_) {
    return a;
  }
  a.name = name.text;
  a.span = name.span;
  if (!defined && Eat(":")) {
    // R4-2 (D1013): `type Name: B1 + B2;` = the bounds of a parameter named
    // Name.
    GenericParam bound;
    bound.name = a.name;
    bound.span = name.span;
    do {
      bound.bounds.push_back(ParsePath());
      if (stopped_) {
        return a;
      }
      bound.bound_args.push_back(At("<") ? ParseTypeArguments() : nullptr);
      if (stopped_) {
        return a;
      }
    } while (Eat("+"));
    a.bound.push_back(std::move(bound));
  }
  if (defined) {
    Need("=");
    a.type = ParseType();
    if (stopped_) {
      return a;
    }
  }
  a.span.m_End = Need(";").span.m_End;
  return a;
}

void Parser::ParseConformanceList(
    Module& m, const Type& target, Span target_span, bool statement,
    const std::vector<TargetPredicate>& conditions, std::optional<size_t> owner,
    bool owner_enumeration) {
  do {
    ConformanceDecl c;
    c.owner = owner;
    c.owner_enumeration = owner_enumeration;
    c.target = target;
    c.target_span = target_span;
    c.statement = statement;
    c.target_conditions = conditions;
    c.span.m_Start = Peek().span.m_Start;
    const bool saw_unsafe = Eat("unsafe");
    const bool saw_not = Eat("not");
    if (saw_unsafe && saw_not) {
      Fail("E0003",
           "'impl unsafe not' is invalid; remove 'unsafe' (opting out is "
           "always safe)",
           {c.span.m_Start, tokens_[position_ - 1].span.m_End});
      return;
    }
    if (saw_not && Eat("unsafe")) {
      Fail("E0003", "'impl not unsafe' is invalid; write `impl not <Marker>`",
           {c.span.m_Start, tokens_[position_ - 1].span.m_End});
      return;
    }
    c.unsafe_marker = saw_unsafe;
    c.negated = saw_not;
    c.interface_span = Peek().span;
    c.interface_type = ParseType();
    if (stopped_) {
      return;
    }
    c.interface_span.m_End = tokens_[position_ - 1].span.m_End;
    c.span.m_End = c.interface_span.m_End;
    m.conformances.push_back(std::move(c));
  } while (Eat(","));
}

bool Parser::QualifierFollows() const {
  long long angle_depth = 0;
  for (size_t i = position_; i < tokens_.size(); ++i) {
    const auto& x = tokens_[i].text;
    if (tokens_[i].kind == Token::kEnd || x == "(" || x == ")" || x == "{" ||
        x == "}" || x == ";" || x == "=") {
      return false;
    }
    if (x == "<") {
      ++angle_depth;
    } else if (!x.empty() && x.front() == '>') {
      if (x.find_first_not_of('>') != std::string::npos) {
        return false;
      }
      angle_depth -= static_cast<long long>(x.size());
      if (angle_depth < 0) {
        return false;
      }
      if (angle_depth == 0) {
        return i + 1 < tokens_.size() && tokens_[i + 1].text == ".";
      }
    }
  }
  return false;
}

bool Parser::ParseBareOwnerParams(size_t from,
                                  std::vector<std::string>& names) const {
  names.clear();
  if (position_ < from + 3 || tokens_[from].text != "<" ||
      tokens_[position_ - 1].text != ">") {
    return false;
  }
  for (size_t i = from + 1; i + 1 < position_; ++i) {
    const bool name_slot = (i - from) % 2 == 1;
    if (name_slot ? tokens_[i].kind != Token::kWord : tokens_[i].text != ",") {
      names.clear();
      return false;
    }
    if (name_slot) {
      names.push_back(tokens_[i].text);
    }
  }
  if ((position_ - from) % 2 == 0) {
    names.clear();
    return false;
  }
  return true;
}

bool Parser::BoundedOwnerArgs(size_t from) const {
  int nesting = 0;
  for (size_t i = from; i < position_; ++i) {
    const auto& t = tokens_[i].text;
    nesting += t == "<" ? 1 : t == ">" ? -1 : t == ">>" ? -2 : 0;
    if (nesting == 1 && t == ":") {
      return true;
    }
  }
  return false;
}

std::optional<Span> Parser::SkipOwnerArgs() {
  if (!At("<")) {
    return std::nullopt;
  }
  constexpr int kMaxDepth = 64;
  int nesting = 0;
  for (size_t i = position_;
       i < tokens_.size() && tokens_[i].kind != Token::kEnd; ++i) {
    const auto& t = tokens_[i].text;
    if (t == "<") {
      ++nesting;
    } else if (t == ">") {
      --nesting;
    } else if (t == ">>") {
      nesting -= 2;
    } else if (t == ";" || t == "{" || t == "}" || t == "(" || t == "=") {
      return std::nullopt;
    }
    if (nesting > kMaxDepth || nesting < 0) {
      return std::nullopt;
    }
    if (nesting == 0) {
      if (i + 1 >= tokens_.size() || tokens_[i + 1].text != ".") {
        return std::nullopt;
      }
      const Span span{tokens_[position_].span.m_Start, tokens_[i].span.m_End};
      position_ = i + 1;
      return span;
    }
  }
  return std::nullopt;
}

std::string Parser::WrittenTokens(size_t from) const {
  std::string text;
  for (size_t i = from; i < position_; ++i) {
    if (i > from && (tokens_[i].span.m_Start > tokens_[i - 1].span.m_End ||
                     tokens_[i - 1].text == ",")) {
      text += ' ';
    }
    text += tokens_[i].text;
  }
  return text;
}

void Parser::RecordOwnerArgs(Module& m, std::optional<Span> args,
                             const std::string& keyword,
                             const std::string& owner, size_t tail_start) {
  if (args) {
    std::string
        path;  // a module path as written: `q::Holder` (paths parse dotted)
    for (const char c : owner) {
      path += c == '.' ? std::string("::") : std::string(1, c);
    }
    m.explicit_owner_args.push_back(
        {path, keyword + ' ' + path + WrittenTokens(tail_start), *args, {}});
  }
}

Parser::ReceiverTail Parser::ParseReceiverTail() {
  ReceiverTail tail;
  Need(".");
  if (stopped_) {
    return tail;
  }
  auto first = MemberName();
  if (stopped_) {
    return tail;
  }
  std::string path = first.text;
  bool module_qualified = false;
  while (Eat("::")) {
    path += '.' + ParseIdentifier().text;
    if (stopped_) {
      return tail;
    }
    module_qualified = true;
  }
  if (!module_qualified && !At(".") && !(At("<") && QualifierFollows())) {
    tail.name = std::move(first);
    return tail;
  }
  Type qualifier{path};
  if (At("<")) {
    qualifier.args = ParseTypeArguments();
    if (stopped_) {
      return tail;
    }
  }
  tail.qualifier = std::move(qualifier);
  Need(".");
  tail.name = MemberName();
  return tail;
}

}  // namespace Agni::syntax_internal
