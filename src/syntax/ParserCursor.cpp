#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::syntax_internal {

const std::vector<std::string>* Parser::OwnerParams(const std::string& owner) {
  if (!owner_generic_names_) {
    owner_generic_names_.emplace();
    for (size_t i = 0; i + 2 < tokens_.size(); ++i) {
      if ((tokens_[i].text != "struct" && tokens_[i].text != "enum") ||
          tokens_[i + 1].kind != Token::kWord || tokens_[i + 2].text != "<") {
        continue;
      }
      auto& generic_names = (*owner_generic_names_)[tokens_[i + 1].text];
      int angle_depth = 1;
      bool expect = true;
      for (size_t j = i + 3; j < tokens_.size() && angle_depth > 0; ++j) {
        const auto& t = tokens_[j].text;
        if (t == "{" || t == ";") {
          break;
        }
        if (t == "<") {
          ++angle_depth;
        } else if (t == ">") {
          --angle_depth;
        } else if (t == ">>") {
          angle_depth -= 2;
        } else if (angle_depth == 1 && t == ",") {
          expect = true;
        } else if (angle_depth == 1 && expect &&
                   tokens_[j].kind == Token::kWord &&
                   !((t == "linear" || t == "ref" || t == "const") &&
                     j + 1 < tokens_.size() &&
                     tokens_[j + 1].kind == Token::kWord)) {
          generic_names.push_back(t);
          expect = false;
        }
      }
    }
  }
  const auto found = owner_generic_names_->find(owner);
  return found == owner_generic_names_->end() ? nullptr : &found->second;
}

void Parser::DropEmbeds(size_t origin) {
  const size_t from =
      origin < tokens_.size() ? tokens_[origin].span.m_Start : SIZE_MAX;
  while (!embeds_.empty() && embeds_.back().start >= from) {
    embeds_.pop_back();
  }
  // H5.4: the gated arms / blocks of the discarded nodes (SelectTarget would
  // touch freed Stmt / Expr).
  std::erase_if(condition_blocks_,
                [&](const auto& site) { return site.start >= from; });
}

E Parser::ParseEmbedding(const Token& at_sign) {
  Mark(at_sign, SyntaxLayout::kPrefix);
  ParseIdentifier();  // `build` (expr() checked it)
  Need("::");
  auto name = ParseIdentifier();
  if (stopped_) {
    return {};
  }
  if (name.text != "embed" && name.text != "embed_text" &&
      name.text != "embed_dir") {
    Fail("E0801",
         "unknown built-in '@build::" + name.text +
             "' in an expression (only @build::embed / @build::embed_text / "
             "@build::embed_dir)",
         {at_sign.span.m_Start, name.span.m_End});
    return {};
  }
  const std::string spelled = "@build::" + name.text;
  auto lparen = Need("(");
  if (stopped_) {
    return {};
  }
  Mark(lparen, SyntaxLayout::kTight);
  if (Peek().kind != Token::kText || Peek().text.front() == '$') {
    Fail("E0802", spelled + " takes one string literal path", Peek().span);
    return {};
  }
  auto path = Take();
  if (At(",")) {
    Fail("E0901", spelled + " does not support options such as `align = N`",
         Peek().span);
    return {};
  }
  Need(")");
  if (stopped_) {
    return {};
  }
  auto e = make_expr();
  e->kind = Expr::Integer;
  if (name.text == "embed_dir") {
    e->literal = Expr::Literal::DirEntries;
    text_literals_ = true;
  } else if (name.text == "embed") {
    e->literal = Expr::Literal::Bytes;
  } else {
    e->literal = Expr::Literal::Text;
    text_literals_ = true;
  }
  if (!TryDecodeText(source_, path, e->text)) {
    stopped_ = true;
    return {};
  }
  e->embed_pending = true;
  embeds_.push_back({e.get(), at_sign.span.m_Start});
  return e;
}

Parser::BodyMark Parser::SaveBodyMark() const {
  return {position_,
          closures_.size(),
          closure_count_,
          hidden_loops_,
          hidden_destructures_,
          embeds_.size(),
          condition_blocks_.size(),
          resyncs_,
          source_.m_Diagnostics.size(),
          source_.m_Warnings.size(),
          {range_value_used_, inclusive_range_used_, text_literals_,
           c_text_literals_, layout_query_used_}};
}

void Parser::RestoreBodyMark(const BodyMark& mark) {
  position_ = mark.pos;
  closures_.resize(mark.closures);
  closure_count_ = mark.closure_count;
  hidden_loops_ = mark.hidden_loops;
  hidden_destructures_ = mark.hidden_destructures;
  embeds_.resize(mark.embeds);
  condition_blocks_.resize(mark.conditions);
  resyncs_ = mark.resyncs;
  source_.m_Diagnostics.resize(mark.diagnostics);
  source_.m_Warnings.resize(mark.warnings);
  range_value_used_ = mark.flags[0];
  inclusive_range_used_ = mark.flags[1];
  text_literals_ = mark.flags[2];
  c_text_literals_ = mark.flags[3];
  layout_query_used_ = mark.flags[4];
}

bool Parser::BodyUnchanged(const BodyMark& mark) const {
  const BodyMark now = SaveBodyMark();
  if (now.closures != mark.closures ||
      now.closure_count != mark.closure_count ||
      now.hidden_loops != mark.hidden_loops ||
      now.hidden_destructures != mark.hidden_destructures ||
      now.embeds != mark.embeds || now.conditions != mark.conditions ||
      now.resyncs != mark.resyncs || now.diagnostics != mark.diagnostics ||
      now.warnings != mark.warnings ||
      !std::equal(std::begin(now.flags), std::end(now.flags),
                  std::begin(mark.flags))) {
    return false;
  }
  // module(): the `StringView` / `CStr` / `WStr` imports scan every token;
  // owner_params() scans `struct` / `enum` heads.
  for (size_t k = mark.pos; k < now.pos && k < tokens_.size(); ++k) {
    const auto& t = tokens_[k];
    if (t.kind == Token::kWord &&
        (t.text == "StringView" || t.text == "CStr" || t.text == "WStr" ||
         t.text == "struct" || t.text == "enum")) {
      return false;
    }
  }
  return true;
}

bool Parser::PortableSignature(const Function& f) {
  return f.name.find('.') == std::string::npos && f.name != "main" &&
         f.destructor_target.empty() && !f.conformance_statement &&
         !f.receiver && !f.method_type && f.generics.empty() &&
         f.owner_generics == 0 && !f.const_fn && !f.async_function &&
         !f.closure && !f.test && !f.bench && f.c_abi == Function::CAbi::None &&
         !f.builtin;
}

bool Parser::DeclOnlySkippable(const Function& f) const {
  return decl_only_bodies_ && type_parameter_names_.empty() &&
         f.generics.empty() && f.owner_generics == 0 &&
         f.owner_bounds.empty() && !f.const_fn && !f.async_function &&
         !f.closure && !f.test && !f.bench && f.c_abi == Function::CAbi::None &&
         !f.builtin && f.destructor_target.empty() &&
         !f.conformance_statement && !f.method_type && f.name != "main";
}

bool Parser::BodyModuleSideEffectsClear(const BodyMark& mark) const {
  const BodyMark now = SaveBodyMark();
  return now.closures == mark.closures &&
         now.closure_count == mark.closure_count && now.embeds == mark.embeds &&
         now.conditions == mark.conditions && now.resyncs == mark.resyncs &&
         now.diagnostics == mark.diagnostics && now.warnings == mark.warnings &&
         std::equal(std::begin(now.flags), std::end(now.flags),
                    std::begin(mark.flags));
}

bool Parser::TrySkipDeclOnlyBody(Function& f) {
  if (!At("{")) {
    return false;
  }
  const size_t saved_pos = position_;
  const bool saved_layout = layout_query_used_;
  const bool saved_text = text_literals_;
  const bool saved_ctext = c_text_literals_;
  const auto restore = [&]() {
    position_ = saved_pos;
    layout_query_used_ = saved_layout;
    text_literals_ = saved_text;
    c_text_literals_ = saved_ctext;
  };
  const Token lbrace = Take();
  Token rbrace = lbrace;
  size_t brace_depth = 1;
  while (brace_depth > 0 && Peek().kind != Token::kEnd) {
    const Token t = Take();
    if (t.kind == Token::kSymbol) {
      if (t.text == "{") {
        ++brace_depth;
      } else if (t.text == "}") {
        --brace_depth;
        if (brace_depth == 0) {
          rbrace = t;
        }
      } else if (t.text == ".." || t.text == "..=" ||
                 (t.text == "@" && Peek().kind == Token::kWord &&
                  (Peek().text == "build" || Peek().text == "target"))) {
        // Range syntax may represent slice slicing, for-headers, or value
        // Range;
        // `@build`/`@target` also need full block parsing to preserve exact
        // imports.
        restore();
        return false;
      }
    } else if (t.kind == Token::kWord) {
      if (t.text == "fn" && Peek().kind == Token::kSymbol &&
          (Peek().text == "(" || Peek().text == "[" || Peek().text == "<")) {
        // Closures lift $closureN functions into Module::functions.
        restore();
        return false;
      }
      if (t.text == "size_of" || t.text == "align_of" ||
          t.text == "offset_of") {
        layout_query_used_ = true;
      }
    } else if (t.kind == Token::kText) {
      if (!t.text.empty() && t.text.front() == '$') {
        // Interpolated $"..." holes can contain arbitrary expressions/closures.
        restore();
        return false;
      }
      if (!t.text.empty() && (t.text.front() == 'c' || t.text.front() == 'w')) {
        c_text_literals_ = true;
      } else if (t.text.empty() || t.text.front() != 'b') {
        text_literals_ = true;
      }
    }
  }
  if (brace_depth != 0) {
    restore();
    return false;
  }
  auto empty = make_stmt();
  empty->kind = Stmt::Block;
  empty->span = {lbrace.span.m_Start, rbrace.span.m_End};
  f.body = std::move(empty);
  f.lazy_body = f.body->span;
  f.body_portable = false;
  return true;
}

bool Parser::RawAddressFollows() const {
  if (type_remainder_ || !At("raw") || position_ + 1 >= tokens_.size()) {
    return false;
  }
  static const std::set<std::string, std::less<>> kOperandKeywords = {
      "mut", "true", "false", "null", "move", "new", "match", "try", "await"};
  const auto& next = tokens_[position_ + 1];
  return (next.kind == Token::kWord &&
          (!ReservedWord(next.text) || kOperandKeywords.contains(next.text))) ||
         next.kind == Token::kNumber || next.kind == Token::kChar ||
         next.kind == Token::kText || next.text == "*" ||
         // H2.2c (D661): `&raw (*p).f` is a raw address; a call of a fn named
         // `raw` is borrowed as `&(raw(..))`.
         next.text == "(";
}

bool Parser::ParseVisibility(std::optional<Span>* std_only, bool* package) {
  if (stopped_) {
    return false;
  }
  if (At("public") && position_ + 1 < tokens_.size()) {
    const auto& nxt = tokens_[position_ + 1].text;
    const bool field_decl =
        package && !std_only && tokens_[position_ + 1].kind == Token::kWord &&
        position_ + 2 < tokens_.size() && tokens_[position_ + 2].text == ":";
    if (field_decl || nxt == "fn" || nxt == "struct" || nxt == "enum" ||
        nxt == "const" || nxt == "type" || nxt == "static" ||
        nxt == "interface" || nxt == "distinct" || nxt == "inline" ||
        nxt == "noinline" || nxt == "unsafe" || nxt == "async" ||
        nxt == "gen" || nxt == "c" || nxt == "reflect" || nxt == "ref" ||
        nxt == "linear" || nxt == "extern" || nxt == "export" || nxt == "@") {
      auto d = diagnostic_rules::error(
          source_, diagnostic_rules::visibility_public_keyword, Peek().span,
          "use 'pub' to expose a declaration", "declare-visibility",
          "Replace `public` with `pub`.");
      d.m_Fix = "pub";
      Fail(std::move(d));
      return false;
    }
  }
  const auto start = Peek().span;
  if (!Eat("pub")) {
    return false;
  }
  // D1106: `pub(pkg)` = public to the modules of the defining package (items,
  // methods, fields).
  if (At("(") && position_ + 2 < tokens_.size() &&
      tokens_[position_ + 1].text == "pkg" &&
      tokens_[position_ + 2].text == ")") {
    if (!package) {
      Fail("E0003", "pub(pkg) applies to declarations and struct fields only",
           start);
      return false;
    }
    Mark(Take(), SyntaxLayout::kTight);
    Take();
    const auto end = Take().span.m_End;
    if (package) {
      *package = true;
    }
    if (std_only) {
      *std_only = Span{start.m_Start, end};
    }
    return true;
  }
  // L7.12: `pub(std)` has been consolidated into `pub(pkg)`.
  if (At("(") && position_ + 2 < tokens_.size() &&
      tokens_[position_ + 1].text == "std" &&
      tokens_[position_ + 2].text == ")") {
    const auto end = tokens_[position_ + 2].span.m_End;
    auto d = diagnostic_rules::error(
        source_, diagnostic_rules::visibility_pub_std, {start.m_Start, end},
        "`pub(std)` has been consolidated into `pub(pkg)`",
        "declare-visibility", "Replace `pub(std)` with `pub(pkg)`.");
    d.m_Fix = "pub(pkg)";
    Fail(std::move(d));
    return false;
  }
  return true;
}

bool Parser::CanRecover() {
  if (source_.m_Diagnostics.empty()) {
    return false;
  }
  const auto& code = source_.m_Diagnostics.back().m_Code;
  if (code != "E0003" && code != "E0004" && code != "E0106") {
    return false;
  }
  if (const size_t limit = ErrorLimit();
      limit != 0 && source_.m_Diagnostics.size() >= limit) {
    Fail("E0002", ErrorLimitNote(limit), Peek().span);
    return false;
  }
  return true;
}

Parser::Recovery Parser::RecoverMember(size_t open, size_t member_start) {
  DropEmbeds(member_start);
  if (!CanRecover()) {
    return Recovery::kPropagate;
  }
  int brace_depth = 0;  // braces open inside the member at the error point
  for (size_t i = open + 1; i < position_; ++i) {
    brace_depth += tokens_[i].text == "{" ? 1 : tokens_[i].text == "}" ? -1 : 0;
  }
  while (Peek().kind != Token::kEnd) {
    if (brace_depth <= 0) {
      if (At("}")) {
        return Recovery::kResume;
      }
      if (position_ > member_start && (At("fn") || At("pub") || At("type"))) {
        return Recovery::kResume;
      }
      if (Eat(";")) {
        return Recovery::kResume;
      }
    }
    if (Eat("{")) {
      ++brace_depth;
    } else if (Eat("}")) {
      if (--brace_depth <= 0) {
        return Recovery::kResume;
      }
    } else {
      Take();
    }
  }
  return Recovery::kResume;
}

bool Parser::ConformanceStatementStart() const {
  if (!StatementWord(position_)) {
    return false;
  }
  size_t i = PathEnd(position_);
  if (i < tokens_.size() && tokens_[i].text == "<") {
    const auto [close, rem] = AngleGroup(i);
    if (close < 0 || rem != 0) {
      return false;  // aborted, or a `>>` run closed past the group (old: depth
                     // < 0)
    }
    i = static_cast<size_t>(close) + 1;
  }
  return i < tokens_.size() && tokens_[i].text == "impl";
}

bool Parser::BoundedStatementHead() const {
  if (!StatementWord(position_)) {
    return false;
  }
  const size_t open = PathEnd(position_);
  if (open >= tokens_.size() || tokens_[open].text != "<") {
    return false;
  }
  const long long close = AngleGroup(open).close;
  if (close < 0) {
    return false;
  }
  for (auto i = open + 2; i < static_cast<size_t>(close); ++i) {
    if (tokens_[i].text == ":" && StatementWord(i - 1)) {
      return true;
    }
  }
  return false;
}

size_t Parser::PathEnd(size_t k) const {
  if (path_ends_.empty()) {
    path_ends_.assign(tokens_.size(), 0);
  }
  std::vector<size_t> chain;
  size_t j = k;
  while (path_ends_[j] == 0 && j + 2 < tokens_.size() &&
         tokens_[j + 1].text == "::" && StatementWord(j + 2)) {
    chain.push_back(j);
    ++statement_scanned_;
    j += 2;
  }
  const size_t end = path_ends_[j] != 0 ? path_ends_[j] : j + 1;
  path_ends_[j] = end;
  for (const size_t c : chain) {
    path_ends_[c] = end;
  }
  return end;
}

Parser::AngleClose Parser::AngleGroup(size_t q0) const {
  if (angle_closes_.empty()) {
    angle_closes_.assign(tokens_.size(), AngleClose{});
  }
  if (angle_closes_[q0].close != -2) {
    return angle_closes_[q0];
  }
  struct Frame {
    size_t q;
    long long depth;  // angle frames
    char closer;      // bracket frames: ')' / ']'; 0 = angle frame
  };
  std::vector<Frame> frames{{q0, 1, 0}};
  const auto abort_all = [&] {
    for (const auto& f : frames) {
      angle_closes_[f.q] = {-1, 0};
    }
    frames.clear();
  };
  // The top frame lost `levels` at token c: close every frame that reaches
  // depth <= 0.
  const auto drop = [&](size_t c, long long levels) {
    while (!frames.empty()) {
      frames.back().depth -= levels;
      if (frames.back().depth > 0) {
        return;
      }
      levels = -frames.back().depth;
      angle_closes_[frames.back().q] = {static_cast<long long>(c), levels};
      frames.pop_back();
    }
  };
  size_t i = q0 + 1;
  while (!frames.empty()) {
    ++statement_scanned_;
    if (i >= tokens_.size()) {
      abort_all();
      break;
    }
    const auto& x = tokens_[i].text;
    const char closer = frames.back().closer;
    if (tokens_[i].kind == Token::kEnd || x == "{" || x == "}" || x == "=" ||
        (x == ";" && closer != ']')) {
      abort_all();
      break;
    }
    if (x == "(" || x == "[" || (closer == 0 && x == "<")) {
      if (const auto known = angle_closes_[i]; known.close == -1) {
        abort_all();
        break;
      } else if (known.close >= 0) {
        i = static_cast<size_t>(known.close);
        if (x == "<") {
          drop(i, known.rem);
        }
      } else if (x == "<") {
        frames.push_back({i, 1, 0});
      } else {
        frames.push_back({i, 0, x == "(" ? ')' : ']'});
      }
    } else if (x == ")" || x == "]") {
      if (closer != x.front()) {
        abort_all();
        break;
      }
      angle_closes_[frames.back().q] = {static_cast<long long>(i), 0};
      frames.pop_back();
    } else if (closer != 0) {
      // inside brackets: `<` / `>` are not angles
    } else if (!x.empty() && x.front() == '>' &&
               x.find_first_not_of('>') == std::string::npos) {
      drop(i, static_cast<long long>(x.size()));
    }
    ++i;
  }
  return angle_closes_[q0];
}

Parser::Recovery Parser::Recover(size_t origin, RecoverySite site) {
  DropEmbeds(origin);
  builtins_.clear();  // H3.1a: a failed declaration's stack is not "unattached"
                      // (E0801)
  user_annotations_.clear();
  if (!CanRecover()) {
    return Recovery::kPropagate;
  }
  const bool declaration = site == RecoverySite::kDeclaration;
  if (position_ == origin && Peek().kind != Token::kEnd) {
    Take();
  }
  int braces = 0;
  static const std::set<std::string> kStatementStarts = {
      "let",   "var",      "if",    "while", "for",    "return",
      "break", "continue", "match", "defer", "discard"};
  while (Peek().kind != Token::kEnd) {
    if (braces == 0) {
      if (declaration &&
          (At("fn") || At("pub") || At("const") || At("type") || At("struct") ||
           At("enum") || At("drop") || At("interface") || At("impl") ||
           ConformanceStatementStart())) {
        return Recovery::kResume;
      }
      if (!declaration && (At("}") || kStatementStarts.contains(Peek().text))) {
        return Recovery::kResume;
      }
      if (!declaration && Eat(";")) {
        return Recovery::kResume;
      }
    }
    if (Eat("{")) {
      ++braces;
    } else if (Eat("}")) {
      if (braces > 0) {
        --braces;
      } else if (declaration) {
        return Recovery::kResume;
      }
    } else {
      Take();
    }
  }
  return Recovery::kResume;
}

const char* Parser::ForeignTokenNote(const std::string& x) const {
  const auto& found = Peek().text;
  if (found == "?") {
    return "Agni propagates an error with a prefix `try`: `let v = try f();` "
           "(no postfix "
           "`?`)";
  }
  if (found == "!" && position_ > 0 &&
      tokens_[position_ - 1].kind == Token::kWord &&
      position_ + 1 < tokens_.size() && tokens_[position_ + 1].text == "(") {
    return "Agni has no macros (`name!(..)`); call a function";
  }
  if (x == "{" && found == "-" && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == ">") {
    return "Agni writes the result type after `:`: `fn f(x: i32): i32 { .. }`";
  }
  // SA.8 (D-C307): Zig's `errdefer f();` reads as the expression `errdefer`
  // missing a `;`.
  if (x == ";" && position_ > 0 && tokens_[position_ - 1].text == "errdefer") {
    return "Agni has no `errdefer`: clean up through an owner's `drop`, a "
           "`defer` whose "
           "call checks a success flag, or a `linear` guard the success path "
           "consumes";
  }
  return nullptr;
}

void Parser::ValidateIdentifier(const Token& token) {
  if (token.kind != Token::kWord || ReservedWord(token.text)) {
    if (token.text == "mut") {
      FailNote(
          "E0003", "expected identifier", token.span,
          "a binding that changes is `var x = ..`; `let` never reassigns (no "
          "`let mut`)");
      return;
    }
    if (token.text == "new" && position_ > 0 && &token == &tokens_[position_] &&
        tokens_[position_ - 1].text == "::") {
      FailNote(
          "E0003", "expected identifier", token.span,
          "type members use `.`: `Type.new()`; `::` only qualifies modules");
      return;
    }
    Fail("E0003", "expected identifier", token.span);
  }
}

S Parser::ParseLazyBody(const Function& f) {
  local_names_.clear();
  for (const auto& p : f.parameters) {
    local_names_.push_back(p.name);
  }
  type_parameter_names_.clear();
  // The file parse recorded this body as portable when it left each flag alone
  // or found it already set by an earlier fn; this parser starts with every
  // flag false, so seed them.
  range_value_used_ = inclusive_range_used_ = text_literals_ =
      c_text_literals_ = layout_query_used_ = true;
  const auto mark = SaveBodyMark();
  auto body = ParseBlock();
  if (stopped_) {
    return nullptr;
  }
  const bool ok =
      f.body_portable ? BodyUnchanged(mark) : BodyModuleSideEffectsClear(mark);
  if (Peek().kind != Token::kEnd || !ok) {
    return nullptr;
  }
  return body;
}

}  // namespace Agni::syntax_internal
