#include "model/declarations.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/annotation.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/annotations.h"
#include "syntax/identifier.h"
#include "syntax/layout.h"
#include "syntax/lexer_internal.h"
#include "syntax/literals.h"
#include "syntax/parser_internal.h"
#include "syntax/token.h"
#include "target.hpp"

namespace crux::syntax_internal {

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
    source_.fail("E0003", "expected single-line string literal C header path",
                 Peek().span);
  }
  out_tok = Take();
  std::string header_spec = DecodeText(source_, out_tok);
  if (!ValidCHeaderSpec(header_spec)) {
    source_.fail("E0003", "invalid C header path '" + header_spec + "'",
                 out_tok.span);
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
    source_.fail("E0003",
                 "cannot derive identifier alias from C header '" +
                     std::string(raw_spec) + "'",
                 span);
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
  while (Eat("::")) {
    name += '.' + ParseIdentifier().text;
    if (qualifiers) {
      ++*qualifiers;
    }
  }
  return name;
}

bool Parser::ParseImportTree(const std::string& prefix,
                             std::vector<ImportItem>& out) {
  Guard guard(*this);
  const auto start = Peek().span.start;
  auto name = ParseIdentifier().text;
  if (!prefix.empty()) {
    name = prefix + '.' + name;
  }
  while (Eat("::")) {
    if (At("{")) {
      const auto open = Take();
      Mark(open, SyntaxLayout::kList);
      if (At("}")) {
        const auto close = Take();  // resync then resumes at the `;`
        source_.fail("E0003", "an import group lists at least one name",
                     {open.span.start, close.span.end});
      }
      do {
        ParseImportTree(name, out);
      } while (Eat(",") && !At("}"));
      Need("}");
      return true;
    }
    if (At("*")) {
      source_.fail(
          "E0003",
          "glob imports are not supported; name each item: import a::{X, Y};",
          Peek().span);
    }
    name += '.' + ParseIdentifier().text;
  }
  if (At(".")) {
    source_.fail("E0003", "imports use '::'; migrate dotted module paths",
                 Peek().span);
  }
  const auto dot = name.find_last_of('.');
  auto alias = name.substr(dot == std::string::npos ? 0 : dot + 1);
  if (Eat("as")) {
    alias = ParseIdentifier().text;
  }
  out.push_back({std::move(name),
                 std::move(alias),
                 {start, tokens_[position_ - 1].span.end}});
  return false;
}

Module Parser::ParseModule() {
  Module m;
  // RF1.b (D1030): `@target::os("windows") module m;` gates the whole module.
  m.target_conditions = ParseTargetAnnotations();
  RefuseUnattached();
  Need("module");
  const auto root = Peek().span;
  m.name = ParsePath();
  if (m.name == "std" || m.name.starts_with("std.")) {
    m.declared_std_root = root;
  }
  if (At(".")) {
    source_.fail("E0003",
                 "module paths use '::'; migrate dotted module declarations",
                 Peek().span);
  }
  Need(";");
  bool declarations_started = false;
  while (Peek().kind != Token::kEnd) {
    auto origin = position_;
    // A module declaration cannot capture parameters of an earlier function.
    local_names_.clear();
    pending_ = {};
    partial_.reset();
    try {
      RefuseUnattached();
      // h3-1a nit: a stacked declaration starts at its first `@`, built-in or
      // target.
      const auto declaration_start = Peek().span.start;
      auto conditions = ParseTargetAnnotations();
      if ((!builtins_.empty() && !DirectiveAttachable()) ||
          (!user_annotations_.empty() && !UserAnnotationAttachable())) {
        RefuseUnattached();  // E0801 before the declaration parses (h3-1a nit)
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
          source_.fail("E0003", "imports must precede other declarations",
                       {declaration_start, Peek().span.start});
        }
        if (At("c") && position_ + 1 < tokens_.size() &&
            tokens_[position_ + 1].kind == Token::kText) {
          Take();  // `c`
          Token header_tok;
          const std::string header_spec = ParseCHeaderSpec(header_tok);
          std::string alias =
              Eat("as") ? ParseIdentifier().text
                        : DeriveCImportAlias(header_spec, header_tok.span);
          auto end = Need(";").span.end;
          PushCImport(m, std::move(alias), header_spec,
                      {declaration_start, end}, std::move(conditions),
                      public_import);
          continue;
        }
        std::vector<ImportItem> items;
        const bool grouped = ParseImportTree({}, items);
        auto end = Need(";").span.end;
        for (auto& item : items) {
          import_aliases_.insert(item.alias);
          // D1104: a grouped item spans its own text (diagnostics, the editor
          // index); a flat import keeps the whole declaration.
          m.imports.push_back(
              {std::move(item.path), std::move(item.alias),
               grouped ? item.span : Span{declaration_start, end}, conditions,
               public_import});
        }
        continue;
      }
      if (IsAtImportCAt(position_)) {
        if (declarations_started) {
          source_.fail("E0003", "imports must precede other declarations",
                       {declaration_start, Peek().span.start});
        }
        Mark(Take(), SyntaxLayout::kPrefix);  // `@`
        ParseIdentifier();                    // `import_c`
        Mark(Need("("), SyntaxLayout::kTight);
        Token header_tok;
        const std::string header_spec = ParseCHeaderSpec(header_tok);
        Need(")");
        std::string alias =
            Eat("as") ? ParseIdentifier().text
                      : DeriveCImportAlias(header_spec, header_tok.span);
        auto end = Need(";").span.end;
        PushCImport(m, std::move(alias), header_spec, {declaration_start, end},
                    std::move(conditions), public_import);
        continue;
      }
      if (IsConstImportCAt(position_)) {
        Take();  // `const`
        std::string alias = ParseIdentifier().text;
        Need("=");
        Mark(Take(), SyntaxLayout::kPrefix);  // `@`
        ParseIdentifier();                    // `import_c`
        Mark(Need("("), SyntaxLayout::kTight);
        Token header_tok;
        std::string header_spec = ParseCHeaderSpec(header_tok);
        Need(")");
        auto end = Need(";").span.end;
        PushCImport(m, std::move(alias), std::move(header_spec),
                    {declaration_start, end}, std::move(conditions),
                    public_import);
        continue;
      }
      declarations_started = true;
      if (At("static_assert")) {
        // H2.3a (spec section 13): parsed as the call the block statement form
        // is.
        auto assertion = ParseExpression();
        const auto end = Need(";").span.end;
        if (assertion->kind != Expr::Call) {
          source_.fail("E0003",
                       "expected static_assert(condition, \"message\");",
                       assertion->span);
        }
        m.static_asserts.push_back({std::move(assertion),
                                    {declaration_start, end},
                                    std::move(conditions)});
        continue;
      }
      if (At("test") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].kind == Token::kText &&
          tokens_[position_ + 1].text.front() == '"') {
        m.functions.push_back(
            ParseTestDeclaration(m, declaration_start, std::move(conditions)));
        continue;
      }
      if (At("bench") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].kind == Token::kText &&
          tokens_[position_ + 1].text.front() == '"') {
        m.functions.push_back(
            BenchDeclaration(m, declaration_start, std::move(conditions)));
        continue;
      }
      Function f;
      f.span = Peek().span;
      f.span.start = declaration_start;
      f.target_conditions = std::move(conditions);
      const auto modifiers_start = Peek().span.start;
      StdOnlyNames std_only(m);
      f.public_symbol = ParseVisibility(&std_only.written, &std_only.package);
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
        std::string prefix =
            modifiers_start < kw.span.start
                ? source_.text.substr(modifiers_start,
                                      kw.span.start - modifiers_start)
                : std::string{};
        while (!prefix.empty() &&
               (prefix.back() == ' ' || prefix.back() == '\t' ||
                prefix.back() == '\r' || prefix.back() == '\n')) {
          prefix.pop_back();
        }
        const Span fix_span =
            prefix.empty() ? kw.span : Span{modifiers_start, kw.span.end};
        auto d = diagnostic_rules::error(
            source_, diagnostic_rules::codegen_inline_keyword, fix_span,
            "`" + kw.text + "` modifier has moved to `@codegen::" + kw.text +
                "`",
            "declare-inline-hint",
            "Move `" + kw.text + "` to `@codegen::" + kw.text +
                "` before the function declaration.");
        d.fix = "@codegen::" + kw.text + (prefix.empty() ? "" : " " + prefix);
        source_.fail(std::move(d));
      }
      // L-7 slice 3: `[pub] const fn f(..)` is a function evaluable at compile
      // time.
      if (At("const") && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].text == "fn") {
        Take();
        f.const_fn = true;
      } else if (Eat("const")) {
        bool assoc_const = false;
        auto name = ParseIdentifier();
        if (At(".")) {
          // R4-11 (D1011): `const T.NAME: X = v;` = a conformance's associated
          // constant, an ordinary constant named `T.NAME`.
          Take();
          name.text += '.' + ParseIdentifier().text;
          assoc_const = true;
        }
        std::vector<BuiltinAnnotation> const_anns;
        AttachBuiltins(const_anns, assoc_const ? 0U : annotations::kConstant);
        Expect(Pending::Kind::kConstant, name.text);
        Need(":");
        auto ty = ParseType();
        Need("=");
        auto value = ParseExpression();
        auto end = Need(";");
        m.constants.push_back({name.text,
                               {},
                               ty,
                               std::move(value),
                               {f.span.start, end.span.end},
                               f.public_symbol});
        m.constants.back().target_conditions = std::move(f.target_conditions);
        continue;
      }
      if (Eat("type")) {
        auto name = ParseIdentifier();
        // R5c.1 slice 3 (as `fn Owner<T>.m`): the formatter keeps written owner
        // args (E0419 in the checker), so their tokens go through the layout as
        // type args; skip_owner_args alone moves past them unrecorded and `agni
        // fmt` dropped them.
        auto owner_args_at = [&]() {
          const size_t owner_start = position_;
          auto args = SkipOwnerArgs();
          if (args && layout_) {
            position_ = owner_start;
            ParseTypeArguments();
          }
          return args;
        };
        auto owner_args = owner_args_at();
        if (At(".") || At("::")) {
          RefuseUnattached();
          // IS1 A1 (spec 20 `assoc_def`): `type T.Name = X;`,
          // `type T.I<A>.Name = X;`, `type q::Sq.Name = X;`.
          if (f.public_symbol) {
            source_.fail("E0003",
                         "an associated type definition has no 'pub'; exposure "
                         "follows the conformance",
                         f.span);
          }
          AssociatedDefinition definition;
          std::string owner = name.text;
          std::string written = name.text;
          while (!owner_args && Eat("::")) {
            const auto part = ParseIdentifier().text;
            owner += '.' + part;
            written += "::" + part;
          }
          if (!owner_args) {
            owner_args = owner_args_at();
          }
          definition.owner = Type{owner};
          const size_t tail_start = position_;
          auto tail = ParseReceiverTail();
          RecordOwnerArgs(m, owner_args, "type", written, tail_start);
          definition.interface = std::move(tail.qualifier);
          definition.name = tail.name.text;
          Need("=");
          // RF2.d.6 (F-045): `type W.T = B.T;` forwards a generic owner's
          // param's associated type (the owner's params, like a method's).
          type_parameter_names_.clear();
          if (const auto* names = owner.find('.') == std::string::npos
                                      ? OwnerParams(owner)
                                      : nullptr) {
            type_parameter_names_ = *names;
          }
          definition.type = ParseType();
          type_parameter_names_.clear();
          definition.span = {f.span.start, Need(";").span.end};
          definition.target_conditions = std::move(f.target_conditions);
          m.associated_definitions.push_back(std::move(definition));
          continue;
        }
        std::vector<BuiltinAnnotation> alias_anns;
        AttachBuiltins(alias_anns, annotations::kTypeAlias);
        Expect(Pending::Kind::kAlias, name.text);
        auto generics = ParseGenericParams();
        Need("=");
        auto target = ParseType();
        auto end = Need(";");
        TypeAlias alias{
            name.text, target, {f.span.start, end.span.end}, f.public_symbol};
        alias.target_conditions = std::move(f.target_conditions);
        alias.generics = std::move(generics);
        m.aliases.push_back(std::move(alias));
        continue;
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
        Enumeration enumeration;
        enumeration.ref_enum = ref_enum;
        enumeration.linear = linear_enum;
        enumeration.span.start = f.span.start;
        const auto enumeration_name = ParseIdentifier();
        enumeration.name = enumeration_name.text;
        Expect(Pending::Kind::kEnumeration, enumeration.name);
        enumeration.module_name = m.name;
        enumeration.public_symbol = f.public_symbol;
        enumeration.target_conditions = std::move(f.target_conditions);
        AttachBuiltins(enumeration.annotations, annotations::kEnum);
        AttachUserAnnotations(enumeration.user_annotations);
        enumeration.generics = ParseGenericParams();
        if (Eat(":")) {
          const size_t repr_start = Peek().span.start;
          enumeration.repr_type = ParseType();
          enumeration.repr_span = {repr_start, tokens_[position_ - 1].span.end};
        }
        if (Eat("impl")) {
          ParseConformanceList(m, Type{enumeration.name}, enumeration_name.span,
                               false, enumeration.target_conditions,
                               m.enumerations.size(), true);
        }
        Mark(Need("{"), SyntaxLayout::kEnum);
        while (!At("}") && Peek().kind != Token::kEnd) {
          // H5.4b: `@build::feature("d3d12") d3d12 { .. },` gates one variant;
          // UA.1: user annotations may attach to variants too.
          std::vector<TargetPredicate> variant_conditions;
          std::vector<BuiltinAnnotation> variant_builtins;
          std::vector<UserAnnotation> variant_users;
          const size_t variant_start = Peek().span.start;
          if (At("@")) {
            variant_conditions = ParseTargetAnnotations();
            AttachBuiltins(variant_builtins, annotations::kVariant);
            AttachUserAnnotations(variant_users);
          }
          auto name = ParseIdentifier();
          Variant variant{name.text, name.span, {}};
          if (!variant_conditions.empty() || !variant_users.empty() ||
              !variant_builtins.empty()) {
            variant.span.start = variant_start;
            variant.target_conditions = std::move(variant_conditions);
            variant.user_annotations = std::move(variant_users);
          }
          if (At("wraps")) {
            // R4b b3 (spec 8): contextual `name wraps E` = one field `cause:
            // E`.
            auto keyword = Need("wraps");
            auto cause = ParseType();
            variant.fields.push_back({"cause", cause, keyword.span, true});
            variant.wraps = true;
          } else if (Eat("{")) {
            MarkPrevious(SyntaxLayout::kList);
            if (!At("}")) {
              do {
                auto field_users = ParseVariantFieldAnnotations();
                bool visible = ParseVisibility();
                auto field = ParseIdentifier();
                Need(":");
                auto field_type = ParseType();
                variant.fields.push_back(
                    {field.text, field_type, field.span, visible});
                variant.fields.back().user_annotations = std::move(field_users);
              } while (Eat(",") && !At("}"));
            }
            variant.span.end = Need("}").span.end;
          } else if (Eat("=")) {
            {
              AstArenaPauseGuard pause;
              variant.discriminant = to_shared_expr(ParseExpression());
            }
            variant.span.end = variant.discriminant->span.end;
            if (At("wraps") || At("{")) {
              source_.fail(
                  "E0003",
                  "a variant with a discriminant cannot have payload fields",
                  Peek().span);
            }
          }
          enumeration.variants.push_back(std::move(variant));
          if (!Eat(",")) {
            break;
          }
        }
        enumeration.span.end = Need("}").span.end;
        m.enumerations.push_back(std::move(enumeration));
        continue;
      }
      if (Eat("distinct")) {
        // H3.1c (spec section 5, section 20 `distinct`): `[pub] distinct D: T;`
        // = a record of one hidden field `repr: T` the checker / lowering treat
        // as T.
        Structure structure;
        structure.distinct = true;
        structure.span.start = f.span.start;
        const auto distinct_name = ParseIdentifier();
        structure.name = distinct_name.text;
        Expect(Pending::Kind::kStructure, structure.name);
        structure.module_name = m.name;
        structure.public_symbol = f.public_symbol;
        structure.target_conditions = std::move(f.target_conditions);
        AttachBuiltins(structure.annotations, annotations::kDistinct);
        Need(":");
        const auto repr_start = Peek().span.start;
        auto repr = ParseType();
        const auto end = Need(";");
        structure.fields.push_back(
            {"repr", repr, {repr_start, end.span.start}, false});
        structure.span.end = end.span.end;
        m.structures.push_back(std::move(structure));
        continue;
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
        Structure structure;
        structure.distinct = c_enum;
        structure.c_enum = c_enum;
        structure.c_opaque = c_opaque;
        structure.span.start = f.span.start;
        const auto declared = ParseIdentifier();
        structure.name = declared.text;
        Expect(Pending::Kind::kStructure, structure.name);
        structure.module_name = m.name;
        structure.public_symbol = f.public_symbol;
        structure.target_conditions = std::move(f.target_conditions);
        AttachBuiltins(structure.annotations, annotations::kDistinct);
        if (c_opaque) {
          structure.span.end = Need(";").span.end;
          m.structures.push_back(std::move(structure));
          continue;
        }
        Span repr_span = declared.span;
        Type repr{"c_int"};
        if (Eat(":")) {
          const auto repr_start = Peek().span.start;
          repr = ParseType();
          repr_span = {repr_start, tokens_[position_ - 1].span.end};
        }
        structure.fields.push_back({"repr", repr, repr_span, false});
        if (Eat("impl")) {
          ParseConformanceList(m, Type{structure.name}, declared.span, false,
                               structure.target_conditions,
                               m.structures.size());
        }
        Mark(Need("{"), SyntaxLayout::kEnum);
        while (!At("}") && Peek().kind != Token::kEnd) {
          const auto member = ParseIdentifier();
          Need("=");
          std::string value;
          if (At("-")) {
            Mark(Take(), SyntaxLayout::kPrefix);
            value = "-";
          }
          const auto number = Take();
          if (number.kind != Token::kNumber) {
            source_.fail("E0003", "a c enum constant takes an integer literal",
                         number.span);
          }
          value += number.text;
          structure.c_enum_members.push_back(
              {member.text, value, {member.span.start, number.span.end}});
          if (!Eat(",")) {
            break;
          }
        }
        structure.span.end = Need("}").span.end;
        m.structures.push_back(std::move(structure));
        continue;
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
      const bool linear_struct = At("linear") &&
                                 position_ + 1 < tokens_.size() &&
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
        Structure structure;
        structure.c_layout = c_struct || c_union;
        structure.c_union = c_union;
        structure.reflect = reflect_struct;
        structure.ref_struct = ref_struct;
        structure.linear = linear_struct;
        structure.span.start = f.span.start;
        const auto structure_name = ParseIdentifier();
        structure.name = structure_name.text;
        Expect(Pending::Kind::kStructure, structure.name);
        structure.module_name = m.name;
        structure.public_symbol = f.public_symbol;
        structure.target_conditions = std::move(f.target_conditions);
        AttachBuiltins(structure.annotations, c_union ? annotations::kCUnion
                                              : c_struct
                                                  ? annotations::kCStruct
                                                  : annotations::kStruct);
        if (c_union) {
          RefuseUnattached();
        } else {
          AttachUserAnnotations(structure.user_annotations);
        }
        structure.generics = ParseGenericParams();
        if (reflect_struct && !structure.generics.empty()) {
          source_.fail("E0901",
                       "reflect of a generic struct is not implemented",
                       structure_name.span);
        }
        if (At(":")) {
          // IS1 A2 (D706, D712): the legacy-list code is retired; `:` after a
          // type name is only a c enum representation.
          source_.fail(
              "E0003",
              "legacy conformance list (`struct T: I`); write `struct T "
              "impl I`",
              Peek().span);
        }
        if (Eat("impl")) {
          ParseConformanceList(m, Type{structure.name}, structure_name.span,
                               false, structure.target_conditions,
                               m.structures.size());
        }
        Mark(Need("{"), SyntaxLayout::kMembers);
        // RF2.d.2 (F-030): field types may project the struct's params
        // (`B.Device`).
        type_parameter_names_.clear();
        for (const auto& g : structure.generics) {
          type_parameter_names_.push_back(g.name);
        }
        const bool gpu_record = std::any_of(
            structure.annotations.begin(), structure.annotations.end(),
            [](const BuiltinAnnotation& a) {
              return a.space == "layout" && a.name == "gpu";
            });
        while (!At("}") && Peek().kind != Token::kEnd) {
          std::vector<UserAnnotation> field_users;
          auto field_annotations = ParseFieldBuiltins(
              gpu_record, c_struct && !c_union, !c_union, &field_users);
          bool package = false;
          bool visible = ParseVisibility(nullptr, &package);
          auto name = ParseIdentifier();
          Need(":");
          auto field_type = ParseType();
          E default_value;
          if (At("=")) {  // RF1.a: `name: T = const_expr;` (spec section 9)
            if (!structure.generics.empty()) {
              source_.fail(
                  "E0901",
                  "field defaults on a generic struct are not supported yet",
                  Peek().span);
            }
            Take();
            default_value = ParseExpression();
          }
          auto end = Need(";");
          structure.fields.push_back({name.text,
                                      field_type,
                                      {name.span.start, end.span.end},
                                      visible});
          structure.fields.back().package_only = package;
          structure.fields.back().annotations = std::move(field_annotations);
          structure.fields.back().user_annotations = std::move(field_users);
          if (default_value) {
            structure.fields.back().has_default = true;
            const Span at = default_value->span;
            m.constants.push_back(
                {default_constant_name(structure.name, name.text),
                 {},
                 field_type,
                 std::move(default_value),
                 at,
                 false});
            m.constants.back().target_conditions = structure.target_conditions;
          }
        }
        type_parameter_names_.clear();
        structure.span.end = Need("}").span.end;
        m.structures.push_back(std::move(structure));
        continue;
      }
      // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
      const bool unsafe_interface = At("unsafe") &&
                                    position_ + 1 < tokens_.size() &&
                                    tokens_[position_ + 1].text == "interface";
      if (unsafe_interface) {
        Take();
      }
      if (Eat("interface")) {
        Interface interface;
        AttachBuiltins(interface.annotations, annotations::kInterface);
        interface.unsafe_interface = unsafe_interface;
        interface.span.start = f.span.start;
        interface.name = ParseIdentifier().text;
        interface.module_name = m.name;
        interface.public_symbol = f.public_symbol;
        interface.target_conditions = std::move(f.target_conditions);
        interface.generics = ParseGenericParams();
        const size_t open = position_;
        Mark(Need("{"), SyntaxLayout::kMembers);
        while (!At("}") && Peek().kind != Token::kEnd) {
          const size_t member_start = position_;
          try {
            if (Eat("type")) {
              const size_t head = tokens_[position_ - 1].span.start;
              interface.types.push_back(ParseAssociatedType(false));
              interface.types.back().head = head;
              continue;
            }
            // R4-11 (D1011): `const NAME: T;` (each conformance gives it).
            if (Eat("const")) {
              AssociatedConst c;
              c.head = tokens_[position_ - 1].span.start;
              auto name = ParseIdentifier();
              c.name = name.text;
              c.span = name.span;
              Need(":");
              c.type = ParseType();
              if (At("=")) {
                source_.fail("E0901",
                             "a default value for an interface constant is not "
                             "supported; each conformance writes `const T." +
                                 c.name + ": .. = ..;`",
                             Peek().span);
              }
              c.span.end = Need(";").span.end;
              interface.constants.push_back(std::move(c));
              continue;
            }
            // DF.3b (D124): `ref type X;` lets a conformance's X borrow.
            if (At("ref") && position_ + 1 < tokens_.size() &&
                tokens_[position_ + 1].text == "type") {
              const size_t head = tokens_[position_].span.start;
              Take();
              Take();
              interface.types.push_back(ParseAssociatedType(false));
              interface.types.back().ref = true;
              interface.types.back().head = head;
              continue;
            }
            Function requirement;
            requirement.span = Peek().span;
            bool req_async = false;
            if (At("async") && position_ + 1 < tokens_.size() &&
                (tokens_[position_ + 1].text == "fn" ||
                 tokens_[position_ + 1].text == "unsafe" ||
                 (tokens_[position_ + 1].text == "gen" &&
                  position_ + 2 < tokens_.size() &&
                  tokens_[position_ + 2].text == "fn"))) {
              const Span async_span = Take().span;
              if (At("gen") && position_ + 1 < tokens_.size() &&
                  tokens_[position_ + 1].text == "fn") {
                Span gen_span = async_span;
                gen_span.end = Take().span.end;
                FailAsyncGenerator(gen_span, "`async gen fn` has been removed");
              }
              req_async = true;
            }
            requirement.unsafe_function = Eat("unsafe");
            if (!req_async && At("async") && position_ + 1 < tokens_.size() &&
                (tokens_[position_ + 1].text == "fn" ||
                 (tokens_[position_ + 1].text == "gen" &&
                  position_ + 2 < tokens_.size() &&
                  tokens_[position_ + 2].text == "fn"))) {
              const Span async_span = Take().span;
              if (At("gen") && position_ + 1 < tokens_.size() &&
                  tokens_[position_ + 1].text == "fn") {
                Span gen_span = async_span;
                gen_span.end = Take().span.end;
                FailAsyncGenerator(gen_span, "`async gen fn` has been removed");
              }
              req_async = true;
            }
            if (At("gen") && position_ + 1 < tokens_.size() &&
                tokens_[position_ + 1].text == "fn") {
              const Span gen_span = Take().span;
              FailNote(
                  "E0901", "`gen fn` has been removed", gen_span,
                  "implement `std::iter::Iterator` with `type Item = ...;` "
                  "instead");
            }
            Need("fn");
            auto name = ParseIdentifier();
            requirement.name = name.text;
            ParseSignature(requirement);
            if (!requirement.parameters.empty() &&
                requirement.parameters.back().params) {
              source_.fail(
                  "E0901",
                  "a `params` interface requirement is not supported yet",
                  requirement.parameters.back().span);
            }
            if (requirement.receiver_view_written) {
              source_.fail(
                  "E0901",
                  "interface requirements cannot declare a receiver view",
                  requirement.receiver_view_span);
            }
            if (At("{")) {
              requirement.body = ParseBlock();
              requirement.has_default_body = true;
              requirement.span.end = requirement.body->span.end;
            } else {
              requirement.span.end = Need(";").span.end;
            }
            requirement.async_function = req_async;
            // A requirement's `<T>` scopes its own signature/body, keeping
            // interface generics.
            type_parameter_names_.clear();
            for (const auto& g : interface.generics) {
              type_parameter_names_.push_back(g.name);
            }
            interface.requirements.push_back(std::move(requirement));
          } catch (const Stop&) {
            // c2 slice 4: a failed member resyncs to the next one; the
            // interface stays poisoned so impls and uses of it stay quiet.
            type_parameter_names_.clear();
            for (const auto& g : interface.generics) {
              type_parameter_names_.push_back(g.name);
            }
            if (RecoverMember(open, member_start) == Recovery::kPropagate) {
              throw;
            }
            interface.poisoned = interface.placeholder = true;
          }
        }
        type_parameter_names_.clear();
        // An interface cut off by the end of input stays by name, poisoned
        // (D227).
        if (!At("}")) {
          interface.poisoned = interface.placeholder = true;
        }
        m.interfaces.push_back(std::move(interface));
        m.interfaces.back().span.end = Need("}").span.end;
        continue;
      }
      bool c_storage = false;  // R6a.7 slice 4: `extern C let / var`
      if ((At("extern") || At("export")) && position_ + 1 < tokens_.size() &&
          tokens_[position_ + 1].kind == Token::kWord) {
        // R6a.1 (spec 14): `extern C fn f(..): R;` / `export C [unsafe] fn
        // f(..) {..}`. H6.1: `extern <abi> fn` / `export <abi> fn`, any ABI
        // name (spec 15).
        const auto keyword = Take();
        const auto abi_token = Take();
        f.abi = AbiWord(keyword.text, abi_token);
        c_storage = keyword.text == "extern" && (At("let") || At("var"));
        if (c_storage && f.abi != Agni::Abi::C) {
          source_.fail(
              "E0610",
              "C storage takes no calling convention: write `extern C " +
                  Peek().text + "`",
              abi_token.span);
        }
        if (!c_storage && !At("fn") &&
            !(At("unsafe") && position_ + 1 < tokens_.size() &&
              tokens_[position_ + 1].text == "fn")) {
          source_.fail(
              "E0610",
              "`" + keyword.text + ' ' + abi_token.text + ' ' + Peek().text +
                  "` is not implemented; only C functions and `extern C let / "
                  "var` are",
              Peek().span);
        }
        f.c_abi = keyword.text == "extern" ? Function::CAbi::Extern
                                           : Function::CAbi::Export;
        // Spec 14: an imported call needs an unsafe block, scalars included.
        f.unsafe_function = f.c_abi == Function::CAbi::Extern;
        if (!c_storage) {
          AttachBuiltins(f.annotations, annotations::kCFunction);  // R6a.8
          AttachUserAnnotations(f.user_annotations);
        }
      }
      if (!At("fn")) {
        // R8.5 (spec 12 rule 8): `[pub] thread_local static NAME: T = init;`,
        // one copy per thread (T need not be Share; no cleanup, E0862).
        bool per_thread = false;
        if (At("thread_local") && position_ + 1 < tokens_.size() &&
            tokens_[position_ + 1].text == "static" && !c_storage) {
          Take();
          per_thread = true;
        }
        if (At("static") && !c_storage) {
          // H4.3 (spec 12 rule 8): `[pub] static NAME: T = init;`, one global
          // the program shares; T Share + constant init are checked (E0862).
          GlobalDeclaration global;
          global.span.start = declaration_start;
          Take();
          global.is_static = true;
          global.per_thread = per_thread;
          global.public_symbol = f.public_symbol;
          global.target_conditions = std::move(f.target_conditions);
          AttachBuiltins(global.annotations, annotations::kStatic);
          for (const auto& a : global.annotations) {
            if (a.space == "link") {
              source_.fail("E0901",
                           "@link:: directives on a static are not implemented",
                           a.span);
            }
          }
          global.name = ParseIdentifier().text;
          Need(":");
          global.annotation = ParseType();
          Need("=");
          global.initializer = ParseExpression();
          global.span.end = Need(";").span.end;
          m.globals.push_back(std::move(global));
          continue;
        }
        if (At("var") || At("let")) {
          GlobalDeclaration global;
          global.span.start = declaration_start;
          global.mutable_binding = Take().text == "var";
          global.public_symbol = f.public_symbol;
          global.target_conditions = std::move(f.target_conditions);
          AttachBuiltins(global.annotations, annotations::kStatic);
          for (const auto& a : global.annotations) {
            if (a.space == "layout" && a.name == "align") {
              // H4.3: only a `static` has storage to align.
              source_.fail(
                  "E0801",
                  "'@layout::align' attaches to a `static`, not a module "
                  "let / var",
                  a.span);
            }
            if (!c_storage && a.space == "link" && a.name == "name") {
              // Spec 15: `@link::name` only on `export` / `extern` items.
              source_.fail(
                  "E0801",
                  "@link::name attaches to extern / export C fn, extern C "
                  "let / var",
                  a.span);
            }
          }
          global.name = ParseIdentifier().text;
          if (Eat(":")) {
            global.annotation = ParseType();
          }
          global.c_extern = c_storage;
          if (c_storage) {
            // Spec 14: an imported declaration names its C type and has no
            // initializer (the storage is defined by the C side).
            if (!global.annotation) {
              source_.fail(
                  "E0603",
                  "an `extern C " +
                      std::string(global.mutable_binding ? "var" : "let") +
                      "` needs its C type: `name: T;`",
                  Peek().span);
            }
            if (At("=")) {
              source_.fail(
                  "E0603",
                  "an imported C global has no initializer; the C side "
                  "defines it",
                  Peek().span);
            }
            global.span.end = Need(";").span.end;
            m.globals.push_back(std::move(global));
            continue;
          }
          Need("=");
          global.initializer = ParseExpression();
          global.span.end = Need(";").span.end;
          m.globals.push_back(std::move(global));
          continue;
        }
        if (Eat("drop")) {
          if (f.public_symbol) {
            source_.fail("E0003", "a destructor has no 'pub' modifier", f.span);
          }
          f.destructor_target = "<pending>";
        }
      }
      if (ConformanceStatementStart() && f.destructor_target.empty()) {
        // IS1 A1 (spec 20 `conformance_stmt`): `T impl I<..>;` at module scope.
        // An item that starts with a type name: a type, then keyword `impl`.
        const Span start = Peek().span;
        // H4.1b (D-H4.2): `Name<T: B, ..>` = a bounded head (marker
        // conditions); the checker refuses it on any interface but Share /
        // Transfer.
        std::vector<GenericParam> bounded;
        Type target;
        if (BoundedStatementHead()) {
          target = Type{ParsePath()};
          bounded = ParseGenericParams();
        } else {
          target = ParseType();
        }
        const Span target_span{start.start, tokens_[position_ - 1].span.end};
        if (!Eat("impl")) {
          source_.fail("E0003", "expected function or constant declaration",
                       start);
        }
        if (f.public_symbol) {
          source_.fail("E0003", "a conformance statement has no 'pub'", f.span);
        }
        const size_t first = m.conformances.size();
        ParseConformanceList(m, target, target_span, true, f.target_conditions);
        for (size_t k = first; k < m.conformances.size(); ++k) {
          m.conformances[k].statement_generics = bounded;
        }
        const auto semi = Need(";");
        if (m.conformances.size() == first + 1) {
          m.conformances[first].statement_span = {start.start, semi.span.end};
        }
        continue;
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
          async_gen_span.end = tokens_[position_ - 1].span.end;
          FailAsyncGenerator(async_gen_span, "`async gen fn` has been removed");
        }
        f.async_function = true;
      } else if (At("gen") && position_ + 1 < tokens_.size() &&
                 tokens_[position_ + 1].text == "fn") {
        const Span gen_span = Take().span;
        FailNote(
            "E0901", "`gen fn` has been removed", gen_span,
            "implement `std::iter::Iterator` with `type Item = ...;` instead");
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
        }
        static const std::set<std::string> kLater = {
            "enum",   "drop",    "c",   "extern", "export",
            "unsafe", "reflect", "var", "let"};
        if (kLater.contains(Peek().text)) {
          source_.fail(
              "E0901",
              "declaration feature '" + Peek().text + "' is not implemented",
              Peek().span);
        }
        source_.fail("E0003", "expected function or constant declaration",
                     Peek().span);
      }
      if (f.c_abi == Function::CAbi::None) {
        // SA.6 slice 3 (D-C296): `@runtime::builtin` on a plain fn.
        AttachBuiltins(f.annotations, annotations::kFunction);
        if (!f.destructor_target.empty()) {
          RefuseUnattached();
        } else {
          AttachUserAnnotations(f.user_annotations);
        }
        f.builtin = std::ranges::any_of(f.annotations, [](const auto& a) {
          return a.space == "runtime" && a.name == "builtin";
        });
        bool task_policy = false;
        for (const auto& a : f.annotations) {
          if (a.space == "task") {
            if (!f.async_function) {
              source_.fail("E0801",
                           DirectiveName(a) + " attaches to an async fn",
                           a.span);
            }
            if (task_policy) {
              source_.fail("E0803",
                           "choose either @task::local or @task::no_share",
                           a.span);
            }
            task_policy = true;
          }
          if (a.space == "codegen" &&
              (a.name == "inline" || a.name == "noinline")) {
            if (!f.inline_hint.empty() && f.inline_hint != a.name) {
              source_.fail(
                  "E0803",
                  "choose either @codegen::inline or @codegen::noinline",
                  a.span);
            }
            f.inline_hint = a.name;
          }
          if (a.space == "codegen" && a.name == "target_feature" && a.text) {
            f.target_features.push_back(*a.text);
            f.target_features.insert(f.target_features.end(),
                                     a.more_texts.begin(), a.more_texts.end());
          }
        }
      }
      Need("fn");
      size_t definition_qualifiers = 0;
      f.name = ParsePath(&definition_qualifiers);
      const size_t owner_start = position_;
      auto owner_args = SkipOwnerArgs();
      std::vector<std::string> respell;
      if (owner_args && !layout_ &&
          ParseBareOwnerParams(owner_start, respell)) {
        // RF2.d.3 (D1071): `fn List<T>.clear` on `struct List<linear T>`
        // narrows the member to non-linear T; the checker keeps E0419 for any
        // other owner.
        const size_t after = position_;
        position_ = owner_start;
        f.owner_bounds_span = Peek().span;
        f.owner_bounds = ParseGenericParams();
        position_ = after;
      } else if (owner_args && BoundedOwnerArgs(owner_start)) {
        // R5c.1 (D-R5c.11): `fn Slice<T: ops::Eq>.contains` re-spells the
        // owner's params to add bounds; the checker matches them against the
        // owner.
        position_ = owner_start;
        f.owner_bounds_span = Peek().span;
        f.owner_bounds = ParseGenericParams();
        owner_args.reset();
      } else if (owner_args && layout_) {
        // R5c.1 slice 3: the formatter keeps a plain `fn Owner<T>.m` (E0419 in
        // the checker) as written, so its tokens go through the layout as type
        // args (fmt-cx `type_arguments`).
        position_ = owner_start;
        ParseTypeArguments();
      }
      if (At(".")) {
        // IS1 A1: `fn q::Sq.m` (module-qualified receiver) and
        // `fn Vec3.Mul<f32>.mul` (interface qualifier) keep their paths.
        const size_t tail_start = position_;
        auto tail = ParseReceiverTail();
        RecordOwnerArgs(m, owner_args, "fn", f.name, tail_start);
        if (owner_args && !respell.empty()) {
          m.explicit_owner_args.back().respell = std::move(respell);
        }
        if (definition_qualifiers || tail.qualifier) {
          f.receiver_path = Type{f.name};
          f.conformance_qualifier = std::move(tail.qualifier);
        }
        f.name += '.' + tail.name.text;
      } else if (definition_qualifiers) {
        source_.fail(
            "E0003",
            "define functions inside their module; members use 'Type.member'",
            {f.span.start, tokens_[position_ - 1].span.end});
      }
      if (At(".") || At("::")) {
        source_.fail("E0003",
                     "define a member with 'fn Type.member', inside its module",
                     Peek().span);
      }
      if (!f.destructor_target.empty()) {
        f.destructor_target = f.name;
        f.name = "$drop." + f.name;
      } else {
        Expect(Pending::Kind::kFunction,
               f.name);  // destructors are never named
      }
      ParseSignature(f);
      for (const auto& p : f.parameters) {
        local_names_.push_back(p.name);
      }
      if (f.c_abi == Function::CAbi::Extern && (At("{") || At("=>"))) {
        // H6.1 (spec 15): the body form `extern <abi> fn f(..) {..}` is a local
        // Agni fn with a foreign convention (a callback / thunk), safe to call
        // unless written `unsafe`.
        f.c_abi = Function::CAbi::Local;
        f.unsafe_function = written_unsafe;
      }
      if (f.c_abi == Function::CAbi::Extern || f.builtin) {
        // No body: the symbol comes from another object / library (or the
        // compiler,
        // `@runtime::builtin`). An empty block keeps passes that walk bodies
        // uniform; checker + lowering skip it.
        if (At("{") || At("=>")) {
          source_.fail("E0603",
                       "a `@runtime::builtin` fn has no body; end it with ';'",
                       Peek().span);
        }
        auto end = Need(";");
        auto empty = make_stmt();
        empty->kind = Stmt::Block;
        empty->span = end.span;
        f.body = std::move(empty);
        type_parameter_names_.clear();
        f.span.end = end.span.end;
        m.functions.push_back(std::move(f));
        continue;
      }
      const size_t resyncs_before = resyncs_;
      try {
        if (AtLazyBody() && PortableSignature(f)) {
          // P2 b4 slice 2: a body the lexer skipped (LexSkipping).
          const auto skipped = Take();
          auto empty = make_stmt();
          empty->kind = Stmt::Block;
          empty->span = skipped.span;
          f.body = std::move(empty);
          f.lazy_body = skipped.span;
          f.body_portable = true;
        } else if (DeclOnlySkippable(f) && TrySkipDeclOnlyBody(f)) {
          // L5.3 Part 1: declaration-only std parse skips balanced `{..}`
          // bodies.
        } else if (At("=>")) {
          f.body = ParseExpressionBody(f);
        } else {
          const auto mark = SaveBodyMark();
          f.body = ParseBlock();
          f.body_portable = PortableSignature(f) && BodyUnchanged(mark);
        }
      } catch (const Stop&) {
        type_parameter_names_.clear();
        if (f.destructor_target.empty()) {
          partial_ = std::move(f);
        }
        throw;
      }
      type_parameter_names_.clear();
      f.partial_body = resyncs_ != resyncs_before;
      f.span.end = f.body->span.end;
      m.functions.push_back(std::move(f));
    } catch (const Stop&) {
      if (Recover(origin, RecoverySite::kDeclaration) == Recovery::kPropagate) {
        throw;
      }
      KeepFailed(m);
    }
  }
  RefuseUnattached();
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
        {lang_item_spec(LangItem::Range).path, range_alias, {}, {}, false});
  }
  if (inclusive_range_used_) {
    m.imports.push_back({lang_item_spec(LangItem::RangeInclusive).path,
                         inclusive_range_alias,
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

Function Parser::ParseTestDeclaration(const Module& m, size_t start,
                                      std::vector<TargetPredicate> conditions) {
  Function f;
  f.test = true;
  f.span = {start, start};
  f.target_conditions = std::move(conditions);
  AttachBuiltins(f.annotations, annotations::kTest);
  for (const auto& a : f.annotations) {
    if (a.space == "test" && a.name == "serial") {
      f.test_serial = true;
    } else if (a.space == "test" && a.name == "tag" && a.text) {
      f.test_tags.push_back(*a.text);
      f.test_tags.insert(f.test_tags.end(), a.more_texts.begin(),
                         a.more_texts.end());
    }
  }
  Take();  // `test`
  const auto literal = Take();
  f.test_name = DecodeText(source_, literal);
  if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
      })) {
    source_.fail("E0880",
                 "a test name is a non-empty string without control characters",
                 literal.span);
  }
  if (Eat("panics")) {
    const auto code = Take();
    const bool valid = code.kind == Token::kWord && code.text.size() == 5 &&
                       code.text[0] == 'P' &&
                       std::all_of(code.text.begin() + 1, code.text.end(),
                                   [](char c) { return c >= '0' && c <= '9'; });
    if (!valid) {
      source_.fail("E0880",
                   "expected a panic code such as P0001 after 'panics'",
                   code.span);
    }
    f.test_panics = code.text;
  }
  size_t tests = 0;
  for (const auto& other : m.functions) {
    tests += other.test ? 1 : 0;
    if (other.test && other.test_name == f.test_name) {
      source_.fail("E0880",
                   "duplicate test name '" + f.test_name + "' in this module",
                   literal.span);
    }
  }
  f.name = "$test" + std::to_string(tests);
  const size_t resyncs_before = resyncs_;
  f.body = ParseBlock();
  f.partial_body = resyncs_ != resyncs_before;
  f.span.end = f.body->span.end;
  return f;
}

Function Parser::BenchDeclaration(const Module& m, size_t start,
                                  std::vector<TargetPredicate> conditions) {
  Function f;
  f.bench = true;
  f.span = {start, start};
  f.target_conditions = std::move(conditions);
  Take();  // `bench`
  const auto literal = Take();
  f.test_name = DecodeText(source_, literal);
  if (f.test_name.empty() || std::ranges::any_of(f.test_name, [](char c) {
        return static_cast<unsigned char>(c) < 0x20 || c == 0x7f;
      })) {
    source_.fail(
        "E0880",
        "a bench name is a non-empty string without control characters",
        literal.span);
  }
  size_t benches = 0;
  for (const auto& other : m.functions) {
    benches += other.bench ? 1 : 0;
    if (other.bench && other.test_name == f.test_name) {
      source_.fail("E0880",
                   "duplicate bench name '" + f.test_name + "' in this module",
                   literal.span);
    }
  }
  f.name = "$bench" + std::to_string(benches);
  ParseSignature(f);
  if (!f.generics.empty() || f.parameters.size() != 1 ||
      f.result.form != Type::Named || f.result.name != "void") {
    source_.fail(
        "E0880",
        "a bench takes one parameter `(b: &mut test::Bencher)` and returns "
        "void",
        literal.span);
  }
  const size_t resyncs_before = resyncs_;
  {
    // Keep the parameter visible only inside the bench. Restoring the
    // previous vector must not allocate while unwinding a failed body.
    struct BenchScope {
      Parser& parser;
      std::vector<std::string> saved;
      ~BenchScope() {
        parser.local_names_ = std::move(saved);
        parser.type_parameter_names_.clear();
      }
    } scope{*this, local_names_};
    local_names_.push_back(f.parameters[0].name);
    f.body = ParseBlock();
  }
  f.partial_body = resyncs_ != resyncs_before;
  f.span.end = f.body->span.end;
  return f;
}

void Parser::KeepFailed(Module& m) {
  const Span span{pending_.start, position_ > 0
                                      ? tokens_[position_ - 1].span.end
                                      : pending_.start};
  auto empty_body = [&] {
    auto body = make_stmt();
    body->kind = Stmt::Block;
    body->span = {span.end, span.end};
    return body;
  };
  if (partial_) {
    partial_->partial_body = true;
    partial_->body = empty_body();
    partial_->span.end = span.end;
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

}  // namespace crux::syntax_internal
