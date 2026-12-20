#include "model/Declarations.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::syntax_internal {

bool Parser::ValidCHeaderSpec(std::string_view raw) {
  if (raw.empty()) {
    return false;
  }
  for (char raw_c : raw) {
    const auto c = static_cast<unsigned char>(raw_c);
    if (c < 0x20 || c > 0x7E) {
      return false;
    }
  }
  std::string_view inner = raw;
  if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
    inner = inner.substr(1, inner.size() - 2);
  }
  if (inner.empty() || inner.find('<') != std::string_view::npos ||
      inner.find('>') != std::string_view::npos ||
      inner.find('\\') != std::string_view::npos ||
      inner.find(':') != std::string_view::npos || inner.front() == '/' ||
      inner.back() == '/') {
    return false;
  }
  size_t pos_seg = 0;
  while (pos_seg < inner.size()) {
    const size_t next = inner.find('/', pos_seg);
    const std::string_view seg = next == std::string_view::npos
                                     ? inner.substr(pos_seg)
                                     : inner.substr(pos_seg, next - pos_seg);
    if (seg.empty() || seg == "." || seg == "..") {
      return false;
    }
    if (next == std::string_view::npos) {
      break;
    }
    pos_seg = next + 1;
  }
  return true;
}

std::string Parser::ParseCHeaderSpec(Token& out_tok) {
  if (Peek().kind != Token::kText || Peek().text.empty() ||
      Peek().text.front() != '"' || Peek().text.starts_with("\"\"\"")) {
    Fail("E0003", "expected single-line string literal C header path",
         Peek().span);
    return {};
  }
  out_tok = Take();
  std::string header_spec;
  if (!TryDecodeText(source_, out_tok, header_spec)) {
    stopped_ = true;
    return {};
  }
  if (!ValidCHeaderSpec(header_spec)) {
    Fail("E0003", "invalid C header path '" + header_spec + "'", out_tok.span);
    return {};
  }
  return header_spec;
}

std::string Parser::DeriveCImportAlias(std::string_view raw_spec, Span span) {
  std::string_view inner = raw_spec;
  if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>') {
    inner = inner.substr(1, inner.size() - 2);
  }
  if (const size_t slash = inner.find_last_of("/\\");
      slash != std::string_view::npos) {
    inner.remove_prefix(slash + 1);
  }
  if (const size_t dot = inner.rfind('.');
      dot != std::string_view::npos && dot > 0) {
    inner = inner.substr(0, dot);
  }
  std::string alias;
  alias.reserve(inner.size());
  for (char c : inner) {
    alias.push_back((Alpha(c) || (!alias.empty() && Digit(c))) ? c : '_');
  }
  if (!ValidIdentifier(alias)) {
    Fail("E0003",
         "cannot derive identifier alias from C header '" +
             std::string(raw_spec) + "'",
         span);
    return {};
  }
  return alias;
}

void Parser::PushCImport(Module& m, std::string alias, std::string header_spec,
                         Span span, std::vector<TargetPredicate> conditions,
                         bool public_import) {
  import_aliases_.insert(alias);
  m.imports.push_back({"c." + alias, std::move(alias), span,
                       std::move(conditions), public_import,
                       std::move(header_spec)});
}

std::string Parser::ParsePath(size_t* qualifiers) {
  auto name = ParseIdentifier().text;
  if (stopped_) {
    return {};
  }
  while (Eat("::")) {
    name += '.' + ParseIdentifier().text;
    if (stopped_) {
      return {};
    }
    if (qualifiers) {
      ++*qualifiers;
    }
  }
  return name;
}

bool Parser::ParseImportTree(const std::string& prefix,
                             std::vector<ImportItem>& out) {
  Guard guard(*this);
  if (!guard) {
    return false;
  }
  const auto start = Peek().span.m_Start;
  auto name = ParseIdentifier().text;
  if (stopped_) {
    return false;
  }
  if (!prefix.empty()) {
    name = prefix + '.' + name;
  }
  while (Eat("::")) {
    if (At("{")) {
      const auto open = Take();
      Mark(open, SyntaxLayout::kList);
      if (At("}")) {
        const auto close = Take();  // resync then resumes at the `;`
        Fail("E0003", "an import group lists at least one name",
             {open.span.m_Start, close.span.m_End});
        return false;
      }
      do {
        ParseImportTree(name, out);
        if (stopped_) {
          return false;
        }
      } while (Eat(",") && !At("}"));
      Need("}");
      return !stopped_;
    }
    if (At("*")) {
      Fail("E0003",
           "glob imports are not supported; name each item: import a::{X, Y};",
           Peek().span);
      return false;
    }
    name += '.' + ParseIdentifier().text;
    if (stopped_) {
      return false;
    }
  }
  if (At(".")) {
    Fail("E0003", "imports use '::'; migrate dotted module paths", Peek().span);
    return false;
  }
  const auto dot = name.find_last_of('.');
  auto alias = name.substr(dot == std::string::npos ? 0 : dot + 1);
  if (Eat("as")) {
    alias = ParseIdentifier().text;
    if (stopped_) {
      return false;
    }
  }
  out.push_back({std::move(name),
                 std::move(alias),
                 {start, tokens_[position_ - 1].span.m_End}});
  return false;
}

Module Parser::ParseModule() {
  Module m;
  // RF1.b (D1030): `@target::os("windows") module m;` gates the whole module.
  m.target_conditions = ParseTargetAnnotations();
  if (stopped_) {
    return m;
  }
  RefuseUnattached();
  if (stopped_) {
    return m;
  }
  Need("module");
  if (stopped_) {
    return m;
  }
  const auto root = Peek().span;
  m.name = ParsePath();
  if (stopped_) {
    return m;
  }
  if (m.name == "std" || m.name.starts_with("std.")) {
    m.declared_std_root = root;
  }
  if (At(".")) {
    Fail("E0003", "module paths use '::'; migrate dotted module declarations",
         Peek().span);
    return m;
  }
  Need(";");
  if (stopped_) {
    return m;
  }
  bool declarations_started = false;
  while (Peek().kind != Token::kEnd) {
    auto origin = position_;
    // A module declaration cannot capture parameters of an earlier function.
    local_names_.clear();
    pending_ = {};
    partial_.reset();
    ParseTopLevelItem(m, declarations_started);
    if (stopped_) {
      if (Recover(origin, RecoverySite::kDeclaration) == Recovery::kPropagate) {
        return m;
      }
      stopped_ = false;
      KeepFailed(m);
    }
  }
  RefuseUnattached();
  if (stopped_) {
    return m;
  }
  // R4d d3 slice 4: literal order (`$closure<N>`), so an enclosing closure's
  // body checks (and rewrites the nested literal) before the nested one, which
  // finishes parsing first.
  std::ranges::stable_sort(closures_, {}, [](const Function& f) {
    return std::stoul(f.name.substr(std::string_view("$closure").size()));
  });
  for (auto& closure : closures_) {
    m.functions.push_back(std::move(closure));
  }
  closures_.clear();
  if (range_value_used_) {
    m.imports.push_back(
        {LangItemSpec(LangItem::Range).m_Path, k_RangeAlias, {}, {}, false});
  }
  if (inclusive_range_used_) {
    m.imports.push_back({LangItemSpec(LangItem::RangeInclusive).m_Path,
                         k_InclusiveRangeAlias,
                         {},
                         {},
                         false});
  }
  if (layout_query_used_ && m.name != "std.memory.core") {
    m.imports.push_back({"std.memory.core.size_of", "$size_of", {}, {}, false});
    m.imports.push_back(
        {"std.memory.core.align_of", "$align_of", {}, {}, false});
    m.imports.push_back(
        {"std.memory.core.offset_of", "$offset_of", {}, {}, false});
  }
  return m;
}

void Parser::ParseTopLevelItem(Module& m, bool& declarations_started) {
  RefuseUnattached();
  if (stopped_) {
    return;
  }
  // h3-1a nit: a stacked declaration starts at its first `@`, built-in or
  // target.
  const auto declaration_start = Peek().span.m_Start;
  auto conditions = ParseTargetAnnotations();
  if (stopped_) {
    return;
  }
  if ((!builtins_.empty() && !DirectiveAttachable()) ||
      (!user_annotations_.empty() && !UserAnnotationAttachable())) {
    RefuseUnattached();  // E0801 before the declaration parses (h3-1a nit)
    if (stopped_) {
      return;
    }
  }
  pending_.start = declaration_start;
  pending_.conditions = conditions;
  const bool public_import =
      At("pub") && position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "import" ||
       IsAtImportCAt(position_ + 1) || IsConstImportCAt(position_ + 1));
  if (public_import) {
    Eat("pub");
  }
  if (Eat("import")) {
    if (declarations_started) {
      Fail("E0003", "imports must precede other declarations",
           {declaration_start, Peek().span.m_Start});
      return;
    }
    if (At("c") && position_ + 1 < tokens_.size() &&
        tokens_[position_ + 1].kind == Token::kText) {
      Take();  // `c`
      Token header_tok;
      const std::string header_spec = ParseCHeaderSpec(header_tok);
      if (stopped_) {
        return;
      }
      std::string alias = Eat("as")
                              ? ParseIdentifier().text
                              : DeriveCImportAlias(header_spec, header_tok.span);
      if (stopped_) {
        return;
      }
      auto end = Need(";").span.m_End;
      if (stopped_) {
        return;
      }
      PushCImport(m, std::move(alias), header_spec, {declaration_start, end},
                  std::move(conditions), public_import);
      return;
    }
    std::vector<ImportItem> items;
    const bool grouped = ParseImportTree({}, items);
    if (stopped_) {
      return;
    }
    auto end = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    for (auto& item : items) {
      import_aliases_.insert(item.alias);
      // D1104: a grouped item spans its own text (diagnostics, the editor
      // index); a flat import keeps the whole declaration.
      m.imports.push_back(
          {std::move(item.path), std::move(item.alias),
           grouped ? item.span : Span{declaration_start, end}, conditions,
           public_import});
    }
    return;
  }
  if (IsAtImportCAt(position_)) {
    if (declarations_started) {
      Fail("E0003", "imports must precede other declarations",
           {declaration_start, Peek().span.m_Start});
      return;
    }
    Mark(Take(), SyntaxLayout::kPrefix);  // `@`
    ParseIdentifier();                    // `import_c`
    auto lparen = Need("(");
    if (stopped_) {
      return;
    }
    Mark(lparen, SyntaxLayout::kTight);
    Token header_tok;
    const std::string header_spec = ParseCHeaderSpec(header_tok);
    if (stopped_) {
      return;
    }
    Need(")");
    if (stopped_) {
      return;
    }
    std::string alias = Eat("as")
                            ? ParseIdentifier().text
                            : DeriveCImportAlias(header_spec, header_tok.span);
    if (stopped_) {
      return;
    }
    auto end = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    PushCImport(m, std::move(alias), header_spec, {declaration_start, end},
                std::move(conditions), public_import);
    return;
  }
  if (IsConstImportCAt(position_)) {
    Take();  // `const`
    std::string alias = ParseIdentifier().text;
    Need("=");
    if (stopped_) {
      return;
    }
    Mark(Take(), SyntaxLayout::kPrefix);  // `@`
    ParseIdentifier();                    // `import_c`
    auto lparen = Need("(");
    if (stopped_) {
      return;
    }
    Mark(lparen, SyntaxLayout::kTight);
    Token header_tok;
    std::string header_spec = ParseCHeaderSpec(header_tok);
    Need(")");
    auto end = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    PushCImport(m, std::move(alias), std::move(header_spec),
                {declaration_start, end}, std::move(conditions), public_import);
    return;
  }
  declarations_started = true;
  if (At("static_assert")) {
    // H2.3a (spec section 13): parsed as the call the block statement form
    // is.
    auto assertion = ParseExpression();
    if (stopped_) {
      return;
    }
    const auto end = Need(";").span.m_End;
    if (stopped_) {
      return;
    }
    if (assertion->kind != Expr::Call) {
      Fail("E0003", "expected static_assert(condition, \"message\");",
           assertion->span);
      return;
    }
    m.static_asserts.push_back(
        {std::move(assertion), {declaration_start, end}, std::move(conditions)});
    return;
  }
  if (At("test") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].kind == Token::kText &&
      tokens_[position_ + 1].text.front() == '"') {
    auto test_fn =
        ParseTestDeclaration(m, declaration_start, std::move(conditions));
    if (stopped_) {
      return;
    }
    m.functions.push_back(std::move(test_fn));
    return;
  }
  if (At("bench") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].kind == Token::kText &&
      tokens_[position_ + 1].text.front() == '"') {
    auto bench_fn =
        BenchDeclaration(m, declaration_start, std::move(conditions));
    if (stopped_) {
      return;
    }
    m.functions.push_back(std::move(bench_fn));
    return;
  }
  Function f;
  f.span = Peek().span;
  f.span.m_Start = declaration_start;
  f.target_conditions = std::move(conditions);
  const auto modifiers_start = Peek().span.m_Start;
  StdOnlyNames std_only(m);
  f.public_symbol = ParseVisibility(&std_only.written, &std_only.package);
  if (stopped_) {
    return;
  }
  f.package_only = std_only.package;
  pending_.visible = f.public_symbol;
  auto inline_fn_follows = [&]() {
    size_t t = position_ + 1;
    if (t < tokens_.size() && tokens_[t].text == "const") {
      ++t;
    }
    if (t < tokens_.size() && tokens_[t].text == "async") {
      ++t;
      if (t < tokens_.size() && tokens_[t].text == "gen") {
        ++t;
      }
    } else if (t < tokens_.size() && tokens_[t].text == "gen") {
      ++t;
    }
    if (t < tokens_.size() && tokens_[t].text == "unsafe") {
      ++t;
    }
    return t < tokens_.size() && tokens_[t].text == "fn";
  };
  if ((At("inline") || At("noinline")) && inline_fn_follows()) {
    const auto kw = Take();
    std::string prefix = modifiers_start < kw.span.m_Start
                             ? source_.m_Text.substr(
                                   modifiers_start,
                                   kw.span.m_Start - modifiers_start)
                             : std::string{};
    while (!prefix.empty() &&
           (prefix.back() == ' ' || prefix.back() == '\t' ||
            prefix.back() == '\r' || prefix.back() == '\n')) {
      prefix.pop_back();
    }
    const Span fix_span =
        prefix.empty() ? kw.span : Span{modifiers_start, kw.span.m_End};
    auto d = diagnostic_rules::error(
        source_, diagnostic_rules::codegen_inline_keyword, fix_span,
        "`" + kw.text + "` modifier has moved to `@codegen::" + kw.text + "`",
        "declare-inline-hint",
        "Move `" + kw.text + "` to `@codegen::" + kw.text +
            "` before the function declaration.");
    d.m_Fix = "@codegen::" + kw.text + (prefix.empty() ? "" : " " + prefix);
    Fail(std::move(d));
    return;
  }
  // L-7 slice 3: `[pub] const fn f(..)` is a function evaluable at compile
  // time.
  if (At("const") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "fn") {
    Take();
    f.const_fn = true;
  } else if (Eat("const")) {
    ParseConstDeclaration(m, f);
    return;
  }
  if (Eat("type")) {
    ParseTypeOrAssocDeclaration(m, f);
    return;
  }
  // R4-13 (D948): `ref enum` / `linear enum` / `linear ref enum` (`ref` and
  // `linear` are plain words elsewhere).
  const bool linear_enum = At("linear") && position_ + 1 < tokens_.size() &&
                           (tokens_[position_ + 1].text == "enum" ||
                            (tokens_[position_ + 1].text == "ref" &&
                             position_ + 2 < tokens_.size() &&
                             tokens_[position_ + 2].text == "enum"));
  if (linear_enum) {
    Take();
  }
  const bool ref_enum = At("ref") && position_ + 1 < tokens_.size() &&
                        tokens_[position_ + 1].text == "enum";
  if (ref_enum) {
    Take();
  }
  if (Eat("enum")) {
    ParseEnumDeclaration(m, f, linear_enum, ref_enum);
    return;
  }
  if (Eat("distinct")) {
    ParseDistinctDeclaration(m, f);
    return;
  }
  // R6a.7 slice 3 (spec 14): `c enum E[: T] [impl I] { a = 1, .. }` = an
  // open distinct E: T (D-C240: T = c_int unless spelled); `c opaque N;` =
  // an incomplete C type (pointer use only).
  const bool c_enum = At("c") && position_ + 1 < tokens_.size() &&
                      tokens_[position_ + 1].text == "enum";
  const bool c_opaque = At("c") && position_ + 1 < tokens_.size() &&
                        tokens_[position_ + 1].text == "opaque";
  if (c_enum || c_opaque) {
    Take();
    Take();
    ParseCTypeDeclaration(m, f, c_enum, c_opaque);
    return;
  }
  // L-7 slice 1 (spec 13): `reflect struct` / `reflect c struct`.
  const bool reflect_struct = At("reflect") &&
                              position_ + 1 < tokens_.size() &&
                              (tokens_[position_ + 1].text == "struct" ||
                               (tokens_[position_ + 1].text == "c" &&
                                position_ + 2 < tokens_.size() &&
                                tokens_[position_ + 2].text == "struct"));
  if (reflect_struct) {
    Take();
  }
  // H3.1b2 (D-C57): `c struct` = a struct with target C layout; H3.1b3: `c
  // union` = the same record with every member at offset 0.
  const bool c_struct = At("c") && position_ + 1 < tokens_.size() &&
                        tokens_[position_ + 1].text == "struct";
  const bool c_union = At("c") && position_ + 1 < tokens_.size() &&
                       tokens_[position_ + 1].text == "union";
  // R4b b6 (D113): `ref struct` = a struct that may hold borrows (`ref` is
  // a plain word elsewhere). DF.4a (spec 9 Linear): `linear struct` /
  // `linear ref struct` (`linear` is a plain word elsewhere).
  const bool linear_struct = At("linear") && position_ + 1 < tokens_.size() &&
                             (tokens_[position_ + 1].text == "struct" ||
                              (tokens_[position_ + 1].text == "ref" &&
                               position_ + 2 < tokens_.size() &&
                               tokens_[position_ + 2].text == "struct"));
  if (linear_struct) {
    Take();
  }
  const bool ref_struct = At("ref") && position_ + 1 < tokens_.size() &&
                          tokens_[position_ + 1].text == "struct";
  if (c_struct || c_union || ref_struct) {
    Take();
  }
  if (c_union) {
    Take();  // `union` is a plain word outside `c union`
  }
  if (c_union || Eat("struct")) {
    ParseStructDeclaration(m, f, reflect_struct, c_struct, c_union, ref_struct,
                           linear_struct);
    return;
  }
  // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
  const bool unsafe_interface = At("unsafe") &&
                                position_ + 1 < tokens_.size() &&
                                tokens_[position_ + 1].text == "interface";
  if (unsafe_interface) {
    Take();
  }
  if (Eat("interface")) {
    ParseInterfaceDeclaration(m, f, unsafe_interface);
    return;
  }
  bool c_storage = false;  // R6a.7 slice 4: `extern C let / var`
  if ((At("extern") || At("export")) && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].kind == Token::kWord) {
    ParseCAbiPrefix(f, c_storage);
    if (stopped_) {
      return;
    }
  }
  if (!At("fn")) {
    if (ParseGlobalDeclaration(m, f, declaration_start, c_storage) ||
        stopped_) {
      return;
    }
    if (Eat("drop")) {
      if (f.public_symbol) {
        Fail("E0003", "a destructor has no 'pub' modifier", f.span);
        return;
      }
      f.destructor_target = "<pending>";
    }
  }
  if (ConformanceStatementStart() && f.destructor_target.empty()) {
    ParseConformanceStatement(m, f);
    return;
  }
  bool written_unsafe = false;
  if (At("unsafe") && position_ + 1 < tokens_.size() &&
      tokens_[position_ + 1].text == "fn") {
    Take();
    f.unsafe_function = true;
    written_unsafe = true;
  }
  if (At("async") && position_ + 1 < tokens_.size() &&
      (tokens_[position_ + 1].text == "fn" ||
       (tokens_[position_ + 1].text == "gen" &&
        position_ + 2 < tokens_.size() &&
        tokens_[position_ + 2].text == "fn"))) {
    Span async_gen_span = Take().span;
    if (Eat("gen")) {
      async_gen_span.m_End = tokens_[position_ - 1].span.m_End;
      FailAsyncGenerator(async_gen_span, "`async gen fn` has been removed");
      return;
    }
    f.async_function = true;
  } else if (At("gen") && position_ + 1 < tokens_.size() &&
             tokens_[position_ + 1].text == "fn") {
    const Span gen_span = Take().span;
    FailNote("E0901", "`gen fn` has been removed", gen_span,
             "implement `std::iter::Iterator` with `type Item = ...;` instead");
    return;
  }
  if (!At("fn")) {
    // SA.11 (D-C305): Rust's `impl I for T` / `unsafe impl` is no item: the
    // plain E0003 plus the AX note naming the Agni conformance form.
    if (At("impl") || (At("unsafe") && position_ + 1 < tokens_.size() &&
                       tokens_[position_ + 1].text == "impl")) {
      FailNote(
          "E0003", "expected function or constant declaration", Peek().span,
          "a conformance is declared on the type: `struct T impl I { .. }` "
          "(or the statement `T impl I;`, `impl unsafe I` for an unsafe "
          "interface) with each method at module scope as `fn T.m`");
      return;
    }
    static const std::set<std::string> kLater = {
        "enum", "drop", "c", "extern", "export", "unsafe", "reflect", "var",
        "let"};
    if (kLater.contains(Peek().text)) {
      Fail("E0901",
           "declaration feature '" + Peek().text + "' is not implemented",
           Peek().span);
      return;
    }
    Fail("E0003", "expected function or constant declaration", Peek().span);
    return;
  }
  ParseFunctionDeclaration(m, f, written_unsafe);
}

void Parser::KeepFailed(Module& m) {
  const Span span{pending_.start, position_ > 0
                                      ? tokens_[position_ - 1].span.m_End
                                      : pending_.start};
  auto empty_body = [&] {
    auto body = make_stmt();
    body->kind = Stmt::Block;
    body->span = {span.m_End, span.m_End};
    return body;
  };
  if (partial_) {
    partial_->partial_body = true;
    partial_->body = empty_body();
    partial_->span.m_End = span.m_End;
    m.functions.push_back(std::move(*partial_));
    partial_.reset();
    return;
  }
  switch (pending_.kind) {
    case Pending::Kind::kNone:
      return;
    case Pending::Kind::kFunction: {
      Function f;
      f.name = pending_.name;
      f.span = span;
      f.public_symbol = pending_.visible;
      f.result = Type{"void"};
      f.body = empty_body();
      f.target_conditions = std::move(pending_.conditions);
      f.poisoned = f.placeholder = true;
      m.functions.push_back(std::move(f));
      return;
    }
    case Pending::Kind::kConstant: {
      Constant c{pending_.name, {}, Type{}, nullptr, span, pending_.visible};
      c.target_conditions = std::move(pending_.conditions);
      c.poisoned = c.placeholder = true;
      m.constants.push_back(std::move(c));
      return;
    }
    case Pending::Kind::kAlias: {
      TypeAlias alias{pending_.name, Type{}, span, pending_.visible};
      alias.target_conditions = std::move(pending_.conditions);
      alias.poisoned = alias.placeholder = true;
      m.aliases.push_back(std::move(alias));
      return;
    }
    case Pending::Kind::kStructure: {
      Structure structure;
      structure.name = pending_.name;
      structure.module_name = m.name;
      structure.span = span;
      structure.public_symbol = pending_.visible;
      structure.target_conditions = std::move(pending_.conditions);
      structure.poisoned = structure.placeholder = true;
      m.structures.push_back(std::move(structure));
      return;
    }
    case Pending::Kind::kEnumeration: {
      Enumeration enumeration;
      enumeration.name = pending_.name;
      enumeration.module_name = m.name;
      enumeration.span = span;
      enumeration.public_symbol = pending_.visible;
      enumeration.target_conditions = std::move(pending_.conditions);
      enumeration.poisoned = enumeration.placeholder = true;
      m.enumerations.push_back(std::move(enumeration));
      return;
    }
  }
}

}  // namespace Agni::syntax_internal
