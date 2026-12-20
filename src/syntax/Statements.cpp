#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Parser.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::syntax_internal {

bool Parser::ForInPatternFollows() const {
  if (position_ >= tokens_.size()) {
    return false;
  }
  if (tokens_[position_].kind == Token::kWord &&
      position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "in" ||
       tokens_[position_ + 1].text == ",")) {
    return true;
  }
  if (tokens_[position_].text != "(" && tokens_[position_].text != "{" &&
      !TypedStructPatternFollows()) {
    return false;
  }
  size_t i = position_;
  int paren = 0;
  int brace = 0;
  int angle = 0;
  bool saw_delim = false;
  while (i < tokens_.size()) {
    const auto& txt = tokens_[i].text;
    if (txt == ";" || tokens_[i].kind == Token::kEnd) {
      return false;
    }
    if (txt == "(") {
      ++paren;
      saw_delim = true;
    } else if (txt == ")") {
      if (paren == 0) {
        return false;
      }
      --paren;
    } else if (txt == "{") {
      ++brace;
      saw_delim = true;
    } else if (txt == "}") {
      if (brace == 0) {
        return false;
      }
      --brace;
    } else if (txt == "<") {
      ++angle;
    } else if (txt == ">" && angle > 0) {
      --angle;
    }
    ++i;
    if (saw_delim && paren == 0 && brace == 0 && angle == 0) {
      return i < tokens_.size() && tokens_[i].text == "in";
    }
  }
  return false;
}

S Parser::ParseRangeFor(S loop) {
  BindingPattern pattern;
  if (At("(") || At("{") || TypedStructPatternFollows()) {
    pattern = ParseBindingPattern(false);
    if (stopped_) {
      return {};
    }
  } else {
    const auto name = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    if (At(",")) {
      FailNote("E0003", "a `for` binds one pattern", Peek().span,
               "index and element: `for ((i, x) in xs.enumerate())`");
      return {};
    }
    pattern.kind = BindingPattern::Kind::kName;
    pattern.name = name.text;
    pattern.span = name.span;
  }
  Need("in");
  const auto tag = std::to_string(++hidden_loops_);
  auto first = ParseExpression();
  if (stopped_) {
    return {};
  }
  const bool range = At("..") || At("..=");
  const bool inclusive = range && Peek().text == "..=";
  E last;
  if (range) {
    Take();
    last = ParseExpression();
    if (stopped_) {
      return {};
    }
  }
  const bool is_method_enum = !range && first->kind == Expr::MethodCall &&
                              first->text == "enumerate" &&
                              first->args.size() == 1 && !first->type_args;
  const bool is_call_enum =
      !range && first->kind == Expr::Call && first->args.empty() &&
      !first->type_args && first->text.ends_with(".enumerate") &&
      first->text.size() > std::string_view(".enumerate").size();
  const bool is_enumerate = is_method_enum || is_call_enum;
  if (is_method_enum) {
    first = std::move(first->args[0]);
    if (first->kind == Expr::Borrow) {
      first->parenthesized = false;
    }
  } else if (is_call_enum) {
    const size_t cut =
        first->text.size() - std::string_view(".enumerate").size();
    auto base = Synthetic(Expr::Name, first->text.substr(0, cut), first->span);
    base->module_segments = first->module_segments;
    first = std::move(base);
  }
  const Span head{first->span.m_Start, Peek().span.m_Start};
  Need(")");
  if (stopped_) {
    return {};
  }
  const size_t saved_locals = local_names_.size();
  CollectBindingNames(pattern, local_names_);
  auto user = ParseBlock();
  local_names_.resize(saved_locals);
  if (stopped_) {
    return {};
  }
  auto wrapper = make_stmt();
  wrapper->kind = Stmt::Block;
  wrapper->range_for = range;
  wrapper->for_enumerate = is_enumerate;
  wrapper->span = {loop->span.m_Start, user->span.m_End};
  const auto index = "$i" + tag;
  E elem_init;
  if (range) {
    const auto end = "$end" + tag;
    const bool end_first = LiteralBound(*first);
    auto start = HiddenBinding(index, true, std::move(first), head);
    auto stop = HiddenBinding(end, false, std::move(last), head);
    if (end_first) {
      wrapper->statements.push_back(std::move(stop));
      wrapper->statements.push_back(std::move(start));
    } else {
      wrapper->statements.push_back(std::move(start));
      wrapper->statements.push_back(std::move(stop));
    }
    auto compare = Synthetic(Expr::Binary, inclusive ? "<=" : "<", head);
    compare->args.push_back(Synthetic(Expr::Name, index, head));
    compare->args.push_back(Synthetic(Expr::Name, end, head));
    loop->condition = std::move(compare);
    elem_init = Synthetic(Expr::Name, index, pattern.span);
  } else {
    const auto view = "$s" + tag;
    // L1 slice 2 (D630): `for (x in &mut xs)` binds `x: &mut T` through an
    // exclusive view. The checker (`for_in_form`) turns the Block into the
    // Iterator protocol form when the iterable is not an array / view (D631,
    // D-C265).
    wrapper->for_in = true;
    const bool exclusive = first->kind == Expr::Borrow &&
                           first->text == "&mut" && !first->parenthesized;
    if (exclusive) {
      first = std::move(first->args[0]);
    }
    wrapper->for_exclusive = exclusive;
    // A value that is not a place (`for (x in mk())`) is bound first: a view
    // cannot borrow a temporary. `&mut mk()` binds a `var`: the exclusive
    // borrow needs a mutable place.
    if (first->kind == Expr::Call || first->kind == Expr::MethodCall ||
        first->kind == Expr::ArrayLiteral || first->kind == Expr::ArrayRepeat ||
        first->kind == Expr::Try || first->kind == Expr::Match ||
        first->kind == Expr::Initializer) {
      const auto owner = "$a" + tag;
      wrapper->statements.push_back(
          HiddenBinding(owner, exclusive, std::move(first), head));
      first = Synthetic(Expr::Name, owner, head);
    }
    auto all = Synthetic(Expr::Index, "", head);
    all->range_index = true;
    all->args.push_back(std::move(first));
    all->args.push_back(Synthetic(Expr::Integer, "0", head));
    // `&xs[..]`: a shared view, so the body may still read `xs` (a `SliceMut` /
    // `&mut` operand would otherwise keep its exclusive access).
    auto shared = Synthetic(Expr::Borrow, exclusive ? "&mut" : "&", head);
    shared->args.push_back(std::move(all));
    wrapper->statements.push_back(
        HiddenBinding(view, false, std::move(shared), head));
    auto start =
        HiddenBinding(index, true, Synthetic(Expr::Integer, "0", head), head);
    start->annotation = Type{"usize"};
    wrapper->statements.push_back(std::move(start));
    auto compare = Synthetic(Expr::Binary, "<", head);
    compare->args.push_back(Synthetic(Expr::Name, index, head));
    compare->args.push_back(Synthetic(Expr::Call, view + ".len", head));
    loop->condition = std::move(compare);
    auto at_index = Synthetic(Expr::Index, "", pattern.span);
    at_index->args.push_back(Synthetic(Expr::Name, view, pattern.span));
    at_index->args.push_back(Synthetic(Expr::Name, index, pattern.span));
    elem_init = Synthetic(Expr::Borrow, exclusive ? "&mut" : "&", pattern.span);
    elem_init->args.push_back(std::move(at_index));
    if (is_enumerate) {
      auto pair = Synthetic(Expr::Initializer, "$tuple", pattern.span);
      pair->field_names = {"0", "1"};
      pair->args.push_back(Synthetic(Expr::Name, index, pattern.span));
      pair->args.push_back(std::move(elem_init));
      elem_init = std::move(pair);
    }
  }
  auto step = make_stmt();
  step->kind = Stmt::Assign;
  step->op = "+=";
  step->span = head;
  step->place = Synthetic(Expr::Name, index, head);
  step->expr = Synthetic(Expr::Integer, "1", head);
  loop->increment = std::move(step);
  if (inclusive) {
    // HX1.4 (L627): `a..=MAX` must not step past the end (`+= 1` overflowed: a
    // debug panic, an endless loop at release).
    const auto end = "$end" + tag;
    wrapper->statements.push_back(InclusiveRangeStep(
        *loop, [&](Span span) { return Synthetic(Expr::Name, index, span); },
        [&](Span span) { return Synthetic(Expr::Name, end, span); }, "$g" + tag,
        head));
  }
  auto body = make_stmt();
  body->kind = Stmt::Block;
  body->span = user->span;
  if (pattern.kind == BindingPattern::Kind::kName) {
    body->statements.push_back(HiddenBinding(
        pattern.name, pattern.mut, std::move(elem_init), pattern.span));
  } else {
    const auto hidden = "$d" + std::to_string(++hidden_destructures_);
    auto head_bind =
        HiddenBinding(hidden, false, std::move(elem_init), pattern.span);
    head_bind->destructure = BuildDestructureInfo(pattern, true);
    body->statements.push_back(std::move(head_bind));
    SplicePatternElements(hidden, pattern, pattern.span, true, body->statements,
                          false);
  }
  body->statements.push_back(std::move(user));
  loop->body = std::move(body);
  loop->span.m_End = wrapper->span.m_End;
  wrapper->statements.push_back(std::move(loop));
  return wrapper;
}

bool Parser::LetNameForm() {
  const auto& word = Peek().text;
  return Peek().kind == Token::kWord && word != "_" && word != "ok" &&
         word != "err" && word != "true" && word != "false" && word != "null" &&
         position_ + 1 < tokens_.size() && tokens_[position_ + 1].text == "=";
}

S Parser::ParseWhileLet(S loop) {
  const auto let = Take();
  loop->condition = Synthetic(Expr::Boolean, "true", let.span);
  const auto stop = [&](Span span) {
    auto brk = make_stmt();
    brk->kind = Stmt::Break;
    brk->span = span;
    auto b = make_stmt();
    b->kind = Stmt::Block;
    b->span = span;
    b->statements.push_back(std::move(brk));
    return b;
  };
  auto inner = make_stmt();
  inner->span.m_Start = let.span.m_Start;
  if (LetNameForm()) {
    inner->kind = Stmt::IfLet;
    inner->name = ParseIdentifier().text;
    if (stopped_) {
      return {};
    }
    local_names_.push_back(inner->name);
    Need("=");
    inner->condition = ParseExpression(1, false);
    inner->body = ParseBlock();
    if (stopped_) {
      return {};
    }
    inner->span.m_End = tokens_[position_ - 1].span.m_End;
    inner->otherwise = stop({inner->span.m_End, inner->span.m_End});
  } else {
    inner = ParseIfLetPattern(std::move(inner));
    if (stopped_) {
      return {};
    }
    auto& rest = *inner->expr->arms[1];
    if (rest.span.m_Start != rest.span.m_End) {
      Fail("E0003", "a `while let` has no `else`", rest.span);
      return {};
    }
    rest.body = stop(rest.span);
  }
  if (At("else")) {
    Fail("E0003", "a `while let` has no `else`", Peek().span);
    return {};
  }
  auto body = make_stmt();
  body->kind = Stmt::Block;
  body->span = inner->span;
  body->statements.push_back(std::move(inner));
  loop->body = std::move(body);
  loop->span.m_End = tokens_[position_ - 1].span.m_End;
  return loop;
}

S Parser::ParseIfLetPattern(S st) {
  auto match = make_expr();
  match->kind = Expr::Match;
  match->span.m_Start = st->span.m_Start;
  auto arm = make_match_arm();
  arm->span.m_Start = Peek().span.m_Start;
  ParseMatchPattern(*arm);
  Need("=");
  auto scrut = ParseExpression(1, false);
  if (stopped_) {
    return {};
  }
  match->args.push_back(std::move(scrut));
  const size_t outer_locals = local_names_.size();
  local_names_.insert(local_names_.end(), arm->bindings.begin(),
                      arm->bindings.end());
  arm->body = ParseBlock();  // R8 carry: pattern bindings are capturable locals
  local_names_.resize(outer_locals);
  if (stopped_) {
    return {};
  }
  arm->span.m_End = tokens_[position_ - 1].span.m_End;
  auto rest = make_match_arm();
  rest->wildcard = true;
  rest->span.m_Start = tokens_[position_ - 1].span.m_End;
  if (Eat("else")) {
    rest->span.m_Start = tokens_[position_ - 1].span.m_Start;
    rest->body = At("if") ? ParseStatement() : ParseBlock();
    if (stopped_) {
      return {};
    }
  } else {
    rest->body = make_stmt();
    rest->body->kind = Stmt::Block;
    rest->body->span = {rest->span.m_Start, rest->span.m_Start};
  }
  rest->span.m_End = tokens_[position_ - 1].span.m_End;
  match->arms.push_back(std::move(arm));
  match->arms.push_back(std::move(rest));
  match->span.m_End = tokens_[position_ - 1].span.m_End;
  st->kind = Stmt::Match;
  st->if_let_pattern = true;
  st->expr = std::move(match);
  st->span.m_End = tokens_[position_ - 1].span.m_End;
  return st;
}

void Parser::ParseIfArm(MatchArm& arm) {
  Guard guard(*this);
  if (!guard) {
    return;
  }
  auto b = make_stmt();
  b->kind = Stmt::Block;
  auto opening = Need("{");
  if (stopped_) {
    return;
  }
  b->span.m_Start = opening.span.m_Start;
  // One line when the whole chain fits and every arm is just its value, else
  // laid out like a match body; no line break after its `}` (`if c { a } else {
  // b } + 1`).
  Mark(opening, SyntaxLayout::kIfArm);
  const size_t outer_locals = local_names_.size();
  const bool outer_tail =
      tail_allowed_;  // a nested `if` expression is the outer arm's tail
  bool tail = false;
  while (!At("}") && Peek().kind != Token::kEnd) {
    auto origin = position_;
    tail_allowed_ = true;
    tail_found_ = false;
    const bool nested_if = At("if") && position_ + 1 < tokens_.size() &&
                           tokens_[position_ + 1].text != "(" &&
                           tokens_[position_ + 1].text != "let";
    auto st = nested_if ? ParseSimpleStatement() : ParseStatement();
    tail_allowed_ = false;
    if (stopped_) {
      spliced_.clear();
      if (Recover(origin, RecoverySite::kStatement) == Recovery::kPropagate) {
        tail_allowed_ = outer_tail;
        tail_found_ = false;
        local_names_.resize(std::min(local_names_.size(), outer_locals));
        return;
      }
      stopped_ = false;
      ++resyncs_;
      continue;
    }
    b->statements.push_back(std::move(st));
    for (auto& part : spliced_) {
      b->statements.push_back(std::move(part));
    }
    spliced_.clear();
    if (tail_found_) {
      tail = true;
      break;
    }
  }
  tail_allowed_ = outer_tail;
  tail_found_ = false;
  local_names_.resize(std::min(local_names_.size(), outer_locals));
  auto closing = Need("}");
  if (stopped_) {
    return;
  }
  b->span.m_End = closing.span.m_End;
  arm.span.m_End = b->span.m_End;
  if (tail) {
    arm.expr = std::move(b->statements.back()->expr);
    b->statements.pop_back();
  }
  if (!tail || !b->statements.empty()) {
    arm.body = std::move(b);
  }
}

S Parser::ParseBlock() {
  Guard guard(*this);
  if (!guard) {
    return {};
  }
  auto b = make_stmt();
  b->kind = Stmt::Block;
  auto opening = Need("{");
  if (stopped_) {
    return {};
  }
  b->span.m_Start = opening.span.m_Start;
  Mark(opening, SyntaxLayout::kBlock);
  const size_t outer_locals = local_names_.size();
  const bool outer_tail =
      std::exchange(tail_allowed_, false);  // D1107: nested block
  while (!At("}") && Peek().kind != Token::kEnd) {
    auto origin = position_;
    auto st = ParseStatement();
    if (stopped_) {
      spliced_.clear();
      if (Recover(origin, RecoverySite::kStatement) == Recovery::kPropagate) {
        local_names_.resize(std::min(local_names_.size(), outer_locals));
        tail_allowed_ = outer_tail;
        return {};
      }
      stopped_ = false;
      ++resyncs_;
      continue;
    }
    b->statements.push_back(std::move(st));
    for (auto& part : spliced_) {
      b->statements.push_back(std::move(part));
    }
    spliced_.clear();
  }
  local_names_.resize(
      std::min(local_names_.size(), outer_locals));  // names end with the block
  tail_allowed_ = outer_tail;
  auto closing = Need("}");
  if (stopped_) {
    return {};
  }
  b->span.m_End = closing.span.m_End;
  return b;
}

E Parser::ValueExpr() {
  auto first = ParseExpression();
  if (stopped_) {
    return {};
  }
  if (!At("..") && !At("..=")) {
    return first;
  }
  const auto dots = Take();
  const bool inclusive = dots.text == "..=";
  (inclusive ? inclusive_range_used_ : range_value_used_) = true;
  auto last = ParseExpression();
  if (stopped_) {
    return {};
  }
  auto range = Synthetic(Expr::Initializer,
                         inclusive ? k_InclusiveRangeAlias : k_RangeAlias,
                         {first->span.m_Start, last->span.m_End});
  range->field_names = {"start", "end"};
  range->args.push_back(std::move(first));
  range->args.push_back(std::move(last));
  TreeLimit(*range);
  if (stopped_) {
    return {};
  }
  return range;
}

bool Parser::DestructureFollows() const {
  if (!(At("let") || At("var")) || position_ + 1 >= tokens_.size()) {
    return false;
  }
  if (tokens_[position_ + 1].text == "(" ||
      tokens_[position_ + 1].text == "{") {
    return true;
  }
  if (position_ + 2 >= tokens_.size() ||
      tokens_[position_ + 1].kind != Token::kWord) {
    return false;
  }
  const auto& next = tokens_[position_ + 2].text;
  return next == "{" || next == "::" || next == "<";
}

Parser::BindingPattern Parser::ParseBindingPattern(bool default_mut) {
  Guard guard(*this);
  BindingPattern result;
  if (!guard) {
    return result;
  }
  if (At("(")) {
    result.kind = BindingPattern::Kind::kTuple;
    const auto opening = Need("(");
    if (stopped_) {
      return result;
    }
    Mark(opening, SyntaxLayout::kList);
    if (At(")")) {
      Fail("E0003", "a tuple pattern needs at least 2 elements",
           Span{opening.span.m_Start, Peek().span.m_End});
      return result;
    }
    while (!At(")")) {
      if (Eat("..")) {
        result.rest = true;
        if (Eat(",") && !At(")")) {
          Fail("E0003", "'..' must be the last element of a tuple pattern",
               Peek().span);
          return result;
        }
        break;
      }
      const size_t idx = result.arity++;
      auto sub = ParseBindingElement(default_mut);
      if (stopped_) {
        return result;
      }
      const Span el_span = sub.span;
      result.fields.push_back(BindingPattern::Field{
          std::to_string(idx), el_span,
          std::make_unique<BindingPattern>(std::move(sub))});
      if (!Eat(",")) {
        break;
      }
    }
    const auto closing = Need(")");
    if (stopped_) {
      return result;
    }
    result.span = {opening.span.m_Start, closing.span.m_End};
    if (result.arity == 0) {
      FailNote("E0003", "use `discard expr;` instead of an empty tuple pattern",
               result.span,
               "write `discard expr;` to explicitly discard a value");
      return result;
    }
    if (result.arity == 1 && !result.rest) {
      Fail("E0003",
           "a single-element tuple pattern is not valid (tuples have at least "
           "2 elements)",
           result.span);
      return result;
    }
    return result;
  }
  result.kind = BindingPattern::Kind::kStruct;
  const Span start = Peek().span;
  if (!At("{")) {
    result.struct_type = ParseType();
    if (stopped_) {
      return result;
    }
  }
  const auto opening = Need("{");
  if (stopped_) {
    return result;
  }
  Mark(opening, SyntaxLayout::kList);
  while (!At("}")) {
    if (Eat("..")) {
      result.rest = true;
      if (Eat(",") && !At("}")) {
        Fail("E0003", "'..' must be the last item in a struct pattern",
             Peek().span);
        return result;
      }
      break;
    }
    const bool saw_var = Eat("var");
    const auto field = ParseIdentifier();
    if (stopped_) {
      return result;
    }
    if (Eat(":")) {
      if (saw_var) {
        Fail("E0003", "put `var` on the bound variable name after ':'",
             field.span);
        return result;
      }
      auto sub = ParseBindingElement(default_mut);
      if (stopped_) {
        return result;
      }
      result.fields.push_back(BindingPattern::Field{
          field.text, field.span,
          std::make_unique<BindingPattern>(std::move(sub))});
    } else {
      auto leaf = std::make_unique<BindingPattern>();
      leaf->kind = BindingPattern::Kind::kName;
      leaf->span = field.span;
      leaf->name = field.text;
      leaf->mut = saw_var || default_mut;
      result.fields.push_back(
          BindingPattern::Field{field.text, field.span, std::move(leaf)});
    }
    if (!Eat(",")) {
      break;
    }
  }
  const auto closing = Need("}");
  if (stopped_) {
    return result;
  }
  result.span = {start.m_Start, closing.span.m_End};
  return result;
}

Parser::BindingPattern Parser::ParseBindingElement(bool default_mut) {
  if (At("(") || At("{") || TypedStructPatternFollows()) {
    return ParseBindingPattern(default_mut);
  }
  BindingPattern el;
  if (Eat("_")) {
    el.kind = BindingPattern::Kind::kWildcard;
    el.span = tokens_[position_ - 1].span;
    return el;
  }
  if (At(".") || ResultPatternFollows()) {
    Fail("E0003",
         "a variant pattern can fail to match: destructure it with `match` or "
         "`if let`, not `let` / `for`",
         Peek().span);
    return el;
  }
  const Span start = Peek().span;
  const bool mut = Eat("var") || default_mut;
  const auto id = ParseIdentifier();
  if (stopped_) {
    return el;
  }
  if (id.text == "_") {
    el.kind = BindingPattern::Kind::kWildcard;
    el.span = id.span;
    if (mut && !default_mut) {
      Fail("E0003", "wildcard '_' cannot be bound with 'var'", start);
      return el;
    }
    return el;
  }
  el.kind = BindingPattern::Kind::kName;
  el.span = {start.m_Start, id.span.m_End};
  el.name = id.text;
  el.mut = mut;
  return el;
}

void Parser::CollectBindingNames(const BindingPattern& bp,
                                 std::vector<std::string>& out) {
  if (bp.kind == BindingPattern::Kind::kName) {
    out.push_back(bp.name);
    return;
  }
  for (const auto& f : bp.fields) {
    if (f.sub) {
      CollectBindingNames(*f.sub, out);
    }
  }
}

std::shared_ptr<Stmt::Destructure> Parser::BuildDestructureInfo(
    const BindingPattern& bp, bool allow_ref) {
  auto d = std::make_shared<Stmt::Destructure>();
  d->tuple = bp.kind == BindingPattern::Kind::kTuple;
  d->arity = bp.arity;
  d->rest = bp.rest;
  d->allow_ref = allow_ref;
  if (bp.struct_type) {
    d->type = *bp.struct_type;
  }
  for (const auto& f : bp.fields) {
    const bool wild = !f.sub || f.sub->kind == BindingPattern::Kind::kWildcard;
    if (d->tuple && wild) {
      continue;
    }
    if (d->tuple) {
      d->indices.push_back(std::stoul(f.key));
    }
    d->fields.push_back(f.key);
    d->spans.push_back(f.span);
    if (wild) {
      d->names.emplace_back("_");
    } else if (f.sub->kind == BindingPattern::Kind::kName) {
      d->names.push_back(f.sub->name);
    } else {
      d->names.emplace_back("$nested");
    }
  }
  return d;
}

void Parser::SplicePatternElements(const std::string& hidden,
                                   const BindingPattern& bp, Span end_span,
                                   bool allow_ref, std::vector<S>& out,
                                   bool record_locals) {
  for (const auto& f : bp.fields) {
    if (!f.sub || f.sub->kind == BindingPattern::Kind::kWildcard) {
      continue;
    }
    auto member = Synthetic(Expr::Member, f.key, f.span);
    member->args.push_back(Synthetic(Expr::Name, hidden, f.span));
    auto moved = Synthetic(Expr::Move, "move", f.span);
    moved->args.push_back(std::move(member));
    if (f.sub->kind == BindingPattern::Kind::kName) {
      auto binding =
          HiddenBinding(f.sub->name, f.sub->mut, std::move(moved), f.sub->span);
      binding->destructure_part = true;
      if (record_locals) {
        local_names_.push_back(f.sub->name);
      }
      out.push_back(std::move(binding));
    } else {
      const auto sub_hidden = "$d" + std::to_string(++hidden_destructures_);
      auto sub = HiddenBinding(sub_hidden, false, std::move(moved), f.span);
      sub->destructure_part = true;
      sub->destructure = BuildDestructureInfo(*f.sub, allow_ref);
      out.push_back(std::move(sub));
      SplicePatternElements(sub_hidden, *f.sub, f.span, allow_ref, out,
                            record_locals);
    }
  }
  auto end = make_stmt();
  end->kind = Stmt::Discard;
  end->expr = Synthetic(Expr::Name, hidden, end_span);
  end->span = end_span;
  end->destructure_part = true;
  end->destructure_end = true;
  out.push_back(std::move(end));
}

S Parser::ParseDestructure(bool semicolon) {
  const auto keyword = Take();
  const auto pattern = ParseBindingPattern(keyword.text == "var");
  if (stopped_) {
    return {};
  }
  std::optional<Type> annotation;
  if (Eat(":")) {
    annotation = ParseType();
    if (stopped_) {
      return {};
    }
  }
  Need("=");
  auto value = ValueExpr();
  if (stopped_) {
    return {};
  }
  if (!semicolon) {
    Fail("E0003", "a destructuring `let` is a statement of its own",
         keyword.span);
    return {};
  }
  Need(";");
  if (stopped_) {
    return {};
  }
  const Span span{keyword.span.m_Start, tokens_[position_ - 1].span.m_End};
  const auto hidden = "$d" + std::to_string(++hidden_destructures_);
  auto head = HiddenBinding(hidden, false, std::move(value), span);
  head->annotation = std::move(annotation);
  head->destructure = BuildDestructureInfo(pattern, false);
  SplicePatternElements(hidden, pattern, span, false, spliced_, true);
  return head;
}

S Parser::ParseSimpleStatement(bool semicolon) {
  if (stopped_) {
    return {};
  }
  if (DestructureFollows()) {
    return ParseDestructure(semicolon);
  }
  auto st = make_stmt();
  st->span.m_Start = Peek().span.m_Start;
  bool is_async_let = false;
  if (At("async") && position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "let" ||
       tokens_[position_ + 1].text == "var")) {
    const Span async_span = Peek().span;
    Take();  // `async`
    if (!semicolon) {
      Fail("E0003", "`async let` is only allowed as a block statement",
           async_span);
      return {};
    }
    if (At("var")) {
      Fail("E0003", "`async let` bindings are immutable; use `async let`",
           Peek().span);
      return {};
    }
    is_async_let = true;
  }
  if (At("let") || At("var")) {
    st->kind = Stmt::Binding;
    st->async_let = is_async_let;
    st->mutable_binding = Take().text == "var";
    if (At("_")) {
      FailNote("E0003", "'let _ = ...' is not valid; use 'discard ...;'",
               Peek().span, "to ignore a value, write `discard expr;`");
      return {};
    }
    auto name = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    st->name = name.text;
    local_names_.push_back(st->name);
    if (Eat(":")) {
      st->annotation = ParseType();
      if (stopped_) {
        return {};
      }
    }
    if (At(";")) {
      Fail("E0901",
           "uninitialized locals are not supported; initialize this binding",
           Peek().span);
      return {};
    }
    Need("=");
    st->expr = ValueExpr();
    if (stopped_) {
      return {};
    }
  } else {
    st->expr = ParseExpression();
    if (stopped_) {
      return {};
    }
    st->kind = Stmt::Expression;
    static const std::set<std::string> kAssignment = {
        "=",  "+=", "-=",  "*=",  "/=",  "%=",  "&=",
        "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};
    if (kAssignment.contains(Peek().text)) {
      st->kind = Stmt::Assign;
      st->op = Take().text;
      if (st->expr->kind == Expr::Initializer && st->expr->text == "$tuple") {
        FailNote("E0106", "destructuring assignment is not supported",
                 st->expr->span,
                 "use `swap(&mut a, &mut b)` or separate assignments");
        return {};
      }
      if (st->expr->kind != Expr::Name && st->expr->kind != Expr::Member &&
          st->expr->kind != Expr::Dereference &&
          st->expr->kind != Expr::Index) {
        Fail("E0106", "assignment requires an addressable place",
             st->expr->span);
        return {};
      }
      st->place = std::move(st->expr);
      st->expr = ValueExpr();
      if (stopped_) {
        return {};
      }
    }
  }
  if (semicolon && tail_allowed_ && st->kind == Stmt::Expression && At("}")) {
    tail_found_ = true;  // D1107: an `if` expression arm's value
  } else if (semicolon) {
    if (st->kind == Stmt::Expression && At("}")) {
      FailNote(
          "E0003", "expected ';', found '}'", Peek().span,
          "a block never yields its last expression: end it with `;`, or write "
          "`return value;` (Agni has no implicit tail return)");
      return {};
    }
    Need(";");
    if (stopped_) {
      return {};
    }
  }
  st->span.m_End = tokens_[position_ - 1].span.m_End;
  return st;
}

bool Parser::AtCondition() const {
  if (!At("@") || position_ + 2 >= tokens_.size() ||
      tokens_[position_ + 2].text != "::") {
    return false;
  }
  const auto& space = tokens_[position_ + 1].text;
  return space == "target" ||
         (space == "build" && position_ + 3 < tokens_.size() &&
          (tokens_[position_ + 3].text == "feature" ||
           tokens_[position_ + 3].text == "profile" ||
           tokens_[position_ + 3].text == "test"));
}

std::vector<TargetPredicate> Parser::GatedPart(const char* what) {
  const size_t start = Peek().span.m_Start;
  auto conditions = ParseTargetAnnotations();
  if (stopped_) {
    return {};
  }
  if (!builtins_.empty() || !user_annotations_.empty()) {
    builtins_.clear();
    user_annotations_.clear();
    Fail("E0122", std::string("a ") + what + " takes conditions only",
         Span{start, Peek().span.m_Start});
    return {};
  }
  return conditions;
}

S Parser::ParseStatement() {
  Guard guard(*this);
  if (!guard) {
    return {};
  }
  if (At("{")) {
    return ParseBlock();
  }
  if (AtCondition()) {
    // H5.4 (spec 16 rule 5): conditions on a block statement; no `else`
    // (D-H5.9).
    const size_t start = Peek().span.m_Start;
    auto conditions = ParseTargetAnnotations();
    if (stopped_) {
      return {};
    }
    if (!builtins_.empty() || !user_annotations_.empty() || !At("{")) {
      Fail("E0122",
           "conditions inside a function attach to block statements only: "
           "`@target::os(\"windows\") { .. }`",
           At("{") ? Span{start, Peek().span.m_Start} : Peek().span);
      return {};
    }
    auto inner = ParseBlock();
    if (stopped_) {
      return {};
    }
    inner->span.m_Start = start;
    condition_blocks_.push_back(
        {std::move(conditions), inner.get(), nullptr, nullptr, start});
    return inner;
  }
  if (At("unsafe") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "{") {
    const auto start = Take().span.m_Start;
    auto inner = ParseBlock();
    if (stopped_) {
      return {};
    }
    inner->unsafe_block = true;
    inner->span.m_Start = start;
    return inner;
  }
  auto st = make_stmt();
  st->span.m_Start = Peek().span.m_Start;
  // L5 (history.md#core-ergonomics section 5, D643): `name: while (...)` /
  // `name: for (...)`.
  if (!type_remainder_ && Peek().kind == Token::kWord &&
      !ReservedWord(Peek().text) && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == ":") {
    const auto label = Take();
    Take();
    if (!At("while") && !At("for") &&
        !(At("const") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == "for")) {
      Fail("E0913", "a label must precede a 'while' or 'for' loop", label.span);
      return {};
    }
    st->label = label.text;
  }
  if (At("match")) {
    st->expr = ParseExpression(1, true, true);
    if (stopped_) {
      return {};
    }
    if (tail_allowed_ && At("}")) {
      st->kind =
          Stmt::Expression;  // D1107: a match as an `if` expression arm's value
      tail_found_ = true;
    } else if (st->expr->kind == Expr::Match) {
      st->kind = Stmt::Match;
      Eat(";");
    } else {
      st->kind = Stmt::Expression;
      Need(";");
    }
  } else if (Eat("if")) {
    st->kind = Stmt::If;
    if (Eat("let")) {
      if (!LetNameForm()) {
        return ParseIfLetPattern(std::move(st));
      }
      st->kind = Stmt::IfLet;
      auto name = ParseIdentifier();
      if (stopped_) {
        return {};
      }
      st->name = name.text;
      local_names_.push_back(st->name);
      Need("=");
      st->condition = ParseExpression(1, false);
    } else {
      auto lparen = Need("(");
      if (stopped_) {
        return {};
      }
      Mark(lparen, SyntaxLayout::kControl);
      st->condition = ParseExpression();
      Need(")");
    }
    st->body = ParseBlock();
    if (!stopped_ && Eat("else")) {
      st->otherwise = At("if") ? ParseStatement() : ParseBlock();
    }
  } else if (Eat("while")) {
    st->kind = Stmt::While;
    if (At("let")) {
      return ParseWhileLet(std::move(st));
    }
    auto lparen = Need("(");
    if (stopped_) {
      return {};
    }
    Mark(lparen, SyntaxLayout::kControl);
    st->condition = ParseExpression();
    Need(")");
    st->body = ParseBlock();
  } else if (Eat("for")) {
    st->kind = Stmt::For;
    auto lparen = Need("(");
    if (stopped_) {
      return {};
    }
    Mark(lparen, SyntaxLayout::kControl);
    if (ForInPatternFollows()) {
      return ParseRangeFor(std::move(st));
    }
    if (!At(";")) {
      st->init = ParseSimpleStatement(false);
    }
    Need(";");
    if (stopped_) {
      return {};
    }
    if (!At(";")) {
      st->condition = ParseExpression();
    }
    Need(";");
    if (stopped_) {
      return {};
    }
    if (!At(")")) {
      st->increment = ParseSimpleStatement(false);
    }
    Need(")");
    if (stopped_) {
      return {};
    }
    st->body = ParseBlock();
  } else if (At("const") && position_ + 1 < tokens_.size() &&
             tokens_[position_ + 1].text == "for") {
    Take();  // const
    Take();  // for
    st->kind = Stmt::ConstFor;
    auto info = std::make_shared<Stmt::ConstForInfo>();
    if (At("<")) {
      info->bounds = ParseGenericParams();
      if (stopped_) {
        return {};
      }
      for (const auto& p : info->bounds) {
        if (p.const_type) {
          Fail("E0003", "`const` parameters are not allowed on `const for`",
               p.span);
          return {};
        }
        if (p.default_type) {
          Fail("E0003", "type defaults are not allowed on `const for`", p.span);
          return {};
        }
      }
    }
    auto lparen = Need("(");
    if (stopped_) {
      return {};
    }
    Mark(lparen, SyntaxLayout::kControl);
    const auto var = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    info->var_name = var.text;
    info->var_span = var.span;
    if (!Eat("in")) {
      Fail("E0003", "expected 'in' in `const for` header", Peek().span);
      return {};
    }
    st->expr = ParseExpression();
    Need(")");
    if (stopped_) {
      return {};
    }
    st->const_for = std::move(info);
    const auto saved_types = type_parameter_names_;
    const auto saved_locals = local_names_;
    struct RestoreConstFor {
      std::vector<std::string>& types;
      std::vector<std::string> saved_t;
      std::vector<std::string>& locals;
      std::vector<std::string> saved_l;
      ~RestoreConstFor() {
        types = std::move(saved_t);
        locals = std::move(saved_l);
      }
    } restore{type_parameter_names_, saved_types, local_names_, saved_locals};
    for (const auto& p : st->const_for->bounds) {
      type_parameter_names_.push_back(p.name);
    }
    local_names_.push_back(st->const_for->var_name);
    st->body = ParseBlock();
  } else if (Eat("discard")) {
    st->kind = Stmt::Discard;
    st->expr = ParseExpression();
    Need(";");
  } else if (At("consume") && position_ + 1 < tokens_.size() &&
             tokens_[position_ + 1].kind == Token::kWord &&
             (tokens_[position_ + 1].text == "self" ||
              (position_ + 2 < tokens_.size() &&
               tokens_[position_ + 2].text == ";"))) {
    Take();
    const Token target = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    if (target.text != "self") {
      Fail("E0003", "'consume' only ends 'self': write 'consume self;'",
           target.span);
      return {};
    }
    auto name = make_expr();
    name->kind = Expr::Name;
    name->text = target.text;
    name->span = target.span;
    st->kind = Stmt::Discard;
    st->destructure_end = true;
    st->consume_self = true;
    st->expr = std::move(name);
    Need(";");
  } else if (Eat("defer")) {
    st->kind = Stmt::Defer;
    st->body = ParseStatement();
  } else if (At("yield")) {
    const auto mark = SaveBodyMark();
    std::vector<std::pair<size_t, SyntaxLayout::Role>> saved_roles;
    size_t saved_type_paths = 0;
    if (layout_) {
      saved_roles = layout_->roles;
      saved_type_paths = layout_->type_paths.size();
    }
    const auto saved_locals = local_names_.size();
    auto simple = ParseSimpleStatement();
    if (!stopped_) {
      return simple;
    }
    const bool post_yield_syntax_error =
        mark.pos + 1 < tokens_.size() &&
        (tokens_[mark.pos + 1].text == ";" ||
         tokens_[mark.pos + 1].text == "." ||
         tokens_[mark.pos + 1].text == "::" ||
         tokens_[mark.pos + 1].text == "(" ||
         tokens_[mark.pos + 1].text == "=" ||
         (tokens_[mark.pos + 1].text.size() >= 2 &&
          tokens_[mark.pos + 1].text.back() == '=' &&
          tokens_[mark.pos + 1].text != "=="));
    const bool reached_assign = [&] {
      for (size_t k = mark.pos + 1; k < position_ && k < tokens_.size(); ++k) {
        const auto& t = tokens_[k].text;
        if (t == "=" || t == "+=" || t == "-=" || t == "*=" || t == "/=" ||
            t == "%=" || t == "&=" || t == "|=" || t == "^=" || t == "<<=" ||
            t == ">>=" || t == "+%=" || t == "-%=" || t == "*%=") {
          return true;
        }
      }
      return false;
    }();
    if (mark.pos + 1 >= tokens_.size() || post_yield_syntax_error ||
        reached_assign) {
      return {};
    }
    const Span word_span = tokens_[mark.pos].span;
    RestoreBodyMark(mark);
    if (layout_) {
      layout_->roles = std::move(saved_roles);
      layout_->type_paths.resize(saved_type_paths);
    }
    local_names_.resize(saved_locals);
    stopped_ = false;
    FailNote("E0901", "`yield` has been removed with `gen fn`", word_span,
             "implement `std::iter::Iterator` with `type Item = ...;` instead");
    return {};
  } else if (Eat("return")) {
    st->kind = Stmt::Return;
    if (!At(";")) {
      st->expr = ValueExpr();
    }
    Need(";");
  } else if (At("break") || At("continue")) {
    st->kind = Take().text == "break" ? Stmt::Break : Stmt::Continue;
    if (!At(";")) {
      st->label = ParseIdentifier().text;
    }
    Need(";");
  } else {
    static const std::set<std::string> kLater = {"unsafe", "match", "discard",
                                                 "drop", "const"};
    if (kLater.contains(Peek().text)) {
      Fail("E0901", "statement feature '" + Peek().text + "' is not implemented",
           Peek().span);
      return {};
    }
    return ParseSimpleStatement();
  }
  if (stopped_) {
    return {};
  }
  st->span.m_End = tokens_[position_ - 1].span.m_End;
  return st;
}

}  // namespace Agni::syntax_internal

namespace Agni {
S InclusiveRangeStep(Stmt& loop, const std::function<E(Span)>& counter,
                     const std::function<E(Span)>& end, const std::string& flag,
                     Span head) {
  const auto make = [&](Expr::Kind kind, std::string text) {
    auto e = make_expr();
    e->kind = kind;
    e->text = std::move(text);
    e->span = head;
    return e;
  };
  const auto block = [&](S inner) {
    auto st = make_stmt();
    st->kind = Stmt::Block;
    st->span = head;
    st->statements.push_back(std::move(inner));
    return st;
  };
  auto both = make(Expr::Binary, "&&");
  both->args.push_back(make(Expr::Name, flag));
  both->args.push_back(std::move(loop.condition));
  loop.condition = std::move(both);
  auto below = make(Expr::Binary, "<");
  below->args.push_back(counter(head));
  below->args.push_back(end(head));
  auto stop = make_stmt();
  stop->kind = Stmt::Assign;
  stop->op = "=";
  stop->span = head;
  stop->place = make(Expr::Name, flag);
  stop->expr = make(Expr::Boolean, "false");
  auto step = make_stmt();
  step->kind = Stmt::If;
  step->span = head;
  step->condition = std::move(below);
  step->body = block(std::move(loop.increment));
  step->otherwise = block(std::move(stop));
  loop.increment = std::move(step);
  auto binding = make_stmt();
  binding->kind = Stmt::Binding;
  binding->name = flag;
  binding->mutable_binding = true;
  binding->expr = make(Expr::Boolean, "true");
  binding->span = head;
  return binding;
}
}  // namespace Agni
