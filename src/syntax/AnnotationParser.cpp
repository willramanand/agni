#include <algorithm>
#include <cctype>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "target.hpp"

namespace Agni::syntax_internal {

std::optional<unsigned long long> Parser::LiteralNumber(
    const std::string& text) {
  std::string digits;
  for (const char c : text) {
    if (c != '_') {
      digits += c;
    }
  }
  int base = 10;
  if (digits.size() > 2 && digits[0] == '0' &&
      std::isalpha(static_cast<unsigned char>(digits[1]))) {
    base = digits[1] == 'x'   ? 16
           : digits[1] == 'o' ? 8
           : digits[1] == 'b' ? 2
                              : 0;
    digits.erase(0, 2);
  }
  if (base == 0 || digits.empty()) {
    return std::nullopt;
  }
  unsigned long long value = 0;
  for (const char c : digits) {
    const int digit =
        std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
        : std::isxdigit(static_cast<unsigned char>(c))
            ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
            : base;
    if (digit >= base ||
        value > (std::numeric_limits<unsigned long long>::max() -
                 static_cast<unsigned>(digit)) /
                    static_cast<unsigned>(base)) {
      return std::nullopt;
    }
    value = value * static_cast<unsigned>(base) + static_cast<unsigned>(digit);
  }
  return value;
}

std::string Parser::DirectiveName(const BuiltinAnnotation& a) {
  if (a.space == "lint" && a.name == "deprecated") {
    return "@deprecated";
  }
  return "@" + a.space + "::" + a.name;
}

void Parser::ParseBuiltinAnnotation(const Token& start, const Token& space,
                                    bool bare_deprecated) {
  BuiltinAnnotation a{bare_deprecated ? "lint" : space.text,
                      bare_deprecated ? "deprecated" : std::string{},
                      std::nullopt, std::nullopt, start.span};
  Token name = space;
  if (!bare_deprecated) {
    Need("::");
    name = ParseIdentifier();
    if (stopped_) {
      return;
    }
    a.name = name.text;
  }
  const auto* entry = annotations::Find(a.space, a.name);
  if (!entry) {
    if (a.space == "layout" && a.name == "cb_element") {
      FailNote("E0801", "annotation '@layout::cb_element' was removed",
               name.span,
               "use `@layout::gpu(...)` for GPU buffer layout checks instead");
      return;
    }
    if (import_aliases_.contains(space.text)) {
      const std::string note_text =
          "'" + space.text +
          "' is a reserved annotation namespace; alias the "
          "import (e.g. `import ... as my_" +
          space.text + ";`) to use user annotations from it";
      FailNote("E0801",
               "unknown built-in annotation '" + DirectiveName(a) + "'",
               name.span, note_text.c_str());
      return;
    }
    Fail("E0801", "unknown built-in annotation '" + DirectiveName(a) + "'",
         name.span);
    return;
  }
  for (const auto& seen : builtins_) {
    if (seen.space == a.space && seen.name == a.name) {
      Fail("E0803", "repeated directive '" + DirectiveName(a) + "'",
           {start.span.m_Start, name.span.m_End});
      return;
    }
  }
  a.span.m_End = name.span.m_End;
  if (entry->argument == annotations::Argument::kDeprecated) {
    if (At("(")) {
      Mark(Take(), SyntaxLayout::kTight);
      if (!At(")")) {
        if (Peek().kind == Token::kText) {
          std::string decoded;
          if (!TryDecodeText(source_, Take(), decoded)) {
            stopped_ = true;
            return;
          }
          a.text = std::move(decoded);
          if (At(",")) {
            Fail(
                "E0802",
                "@deprecated(\"...\") takes one reason string; for named "
                "fields write `@deprecated(since = \"...\", note = \"...\")`",
                Peek().span);
            return;
          }
        } else {
          bool seen_since = false;
          bool seen_note = false;
          std::string since_val;
          std::string note_val;
          do {
            if (Peek().kind != Token::kWord) {
              Fail("E0802",
                   "@deprecated takes a string literal or named fields "
                   "`since = \"...\", note = \"...\"`",
                   Peek().span);
              return;
            }
            const auto key = Take();
            if (key.text != "since" && key.text != "note") {
              Fail("E0802",
                   "unknown @deprecated field '" + key.text +
                       "'; expected `since` or `note`",
                   key.span);
              return;
            }
            if (!Eat("=")) {
              Fail("E0802",
                   "@deprecated field '" + key.text + "' requires `= \"...\"`",
                   Peek().span);
              return;
            }
            if (Peek().kind != Token::kText) {
              Fail("E0802",
                   "@deprecated '" + key.text +
                       "' value must be a string "
                       "literal",
                   Peek().span);
              return;
            }
            std::string val;
            if (!TryDecodeText(source_, Take(), val)) {
              stopped_ = true;
              return;
            }
            if (key.text == "since") {
              if (seen_since) {
                Fail("E0802", "duplicate 'since' argument in @deprecated",
                     key.span);
                return;
              }
              seen_since = true;
              since_val = std::move(val);
            } else {
              if (seen_note) {
                Fail("E0802", "duplicate 'note' argument in @deprecated",
                     key.span);
                return;
              }
              seen_note = true;
              note_val = std::move(val);
            }
          } while (Eat(",") && !At(")"));
          if (seen_since || seen_note) {
            a.text = seen_note ? std::move(note_val) : std::string{};
            if (seen_since) {
              a.more_texts.push_back(std::move(since_val));
            }
          }
        }
      }
      a.span.m_End = Need(")").span.m_End;
      if (stopped_) {
        return;
      }
    }
    builtins_.push_back(std::move(a));
    return;
  }
  bool parenthesized = false;
  if (At("(")) {
    parenthesized = true;
    Mark(Take(), SyntaxLayout::kTight);
    if (!At(")")) {
      auto argument = Take();
      if (argument.kind == Token::kNumber) {
        a.number = LiteralNumber(argument.text);
        if (!a.number) {
          Fail("E0802",
               DirectiveName(a) + " takes an unsuffixed integer literal",
               argument.span);
          return;
        }
      } else if (argument.kind == Token::kText) {
        std::string decoded;
        if (!TryDecodeText(source_, argument, decoded)) {
          stopped_ = true;
          return;
        }
        a.text = std::move(decoded);
      } else if (argument.kind == Token::kWord) {
        // H3.1b3 (D702): a const item name, `m::NAME` across modules; the
        // checker folds it (and checks its range) before layouts.
        std::string constant = argument.text;
        Span constant_span = argument.span;
        while (At("::")) {
          Take();
          const auto part = ParseIdentifier();
          if (stopped_) {
            return;
          }
          constant += "." + part.text;
          constant_span.m_End = part.span.m_End;
        }
        a.constant = std::move(constant);
        a.constant_span = constant_span;
      } else {
        Fail("E0802",
             DirectiveName(a) +
                 " takes an integer literal, a const name or a text",
             argument.span);
        return;
      }
      // H7.4 / UA.1 / Test tags: FeatureList / TargetList / TagList take
      // comma-separated texts.
      while (entry &&
             (entry->argument == annotations::Argument::kFeatureList ||
              entry->argument == annotations::Argument::kTargetList ||
              entry->argument == annotations::Argument::kTagList) &&
             a.text && At(",")) {
        Take();
        const auto more = Take();
        if (more.kind != Token::kText) {
          Fail("E0802",
               DirectiveName(a) +
                   (entry->argument == annotations::Argument::kTargetList
                        ? " takes target names as texts"
                    : entry->argument == annotations::Argument::kTagList
                        ? " takes tag names as texts"
                        : " takes feature names as texts"),
               more.span);
          return;
        }
        std::string decoded;
        if (!TryDecodeText(source_, more, decoded)) {
          stopped_ = true;
          return;
        }
        a.more_texts.push_back(std::move(decoded));
        if (a.more_texts.size() > 255) {  // + the first > 256 (list bound)
          Fail("E0802",
               DirectiveName(a) +
                   (entry->argument == annotations::Argument::kTargetList
                        ? " takes at most 256 targets"
                    : entry->argument == annotations::Argument::kTagList
                        ? " takes at most 256 tags"
                        : " takes at most 256 features"),
               more.span);
          return;
        }
      }
      if (At(",")) {
        Fail("E0802", DirectiveName(a) + " takes at most one argument",
             Peek().span);
        return;
      }
    }
    a.span.m_End = Need(")").span.m_End;
    if (stopped_) {
      return;
    }
  }
  auto bad = [&](const std::string& message) {
    Fail("E0802", DirectiveName(a) + " " + message, a.span);
  };
  const bool numeric =
      entry->argument == annotations::Argument::kPowerOfTwo ||
      entry->argument == annotations::Argument::kOptionalPowerOfTwo ||
      entry->argument == annotations::Argument::kBitWidth;
  if (a.constant) {
    if (!numeric) {
      bad("takes no const name");
      return;
    }
    builtins_.push_back(
        std::move(a));  // range checked when the checker folds it
    return;
  }
  auto power_of_two = [&] {
    const auto n = a.number.value_or(0);
    if (!a.number || n == 0 || (n & (n - 1)) != 0 ||
        n > annotations::kMaxAlignment) {
      bad("takes a power of two from 1 to 2^32");
      return false;
    }
    return true;
  };
  switch (entry->argument) {
    case annotations::Argument::kNone:
      if (parenthesized) {
        bad("takes no argument");
        return;
      }
      break;
    case annotations::Argument::kPowerOfTwo:
      if (!power_of_two()) {
        return;
      }
      break;
    case annotations::Argument::kOptionalPowerOfTwo:
      if (parenthesized && !power_of_two()) {
        return;
      }
      break;
    case annotations::Argument::kBitWidth:
      // H3.3a: 0 and widths past the field type are E0842 (checker
      // check_bitfield).
      if (!a.number) {
        bad("takes a bit width from 1 to the field's width");
        return;
      }
      break;
    case annotations::Argument::kChoice: {
      bool known = false;
      for (const auto choice : entry->choices) {
        known = known || (a.text && *a.text == choice);
      }
      if (!known) {
        std::string list;
        for (const auto choice : entry->choices) {
          list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
        }
        bad("takes one of " + list);
        return;
      }
      break;
    }
    case annotations::Argument::kTargetValue:
    case annotations::Argument::kDeprecated:
      break;  // handled before this switch
    case annotations::Argument::kEmbedPath:
      Fail("E0801",
           DirectiveName(a) + " is an expression (`let data = " +
               DirectiveName(a) + "(\"file\");`), not a declaration directive",
           a.span);
      return;
    case annotations::Argument::kFeatureList:
      // H7.4: names are checked against the target's table by the checker
      // (E0802).
      if (!a.text) {
        bad("takes feature names as texts: "
            "`@codegen::target_feature(\"avx2\")`");
        return;
      }
      break;
    case annotations::Argument::kSymbol:
      // R6a.8: the symbol's spelling is checked with the declaration (E0603 /
      // E0611).
      if (!a.text) {
        bad("takes the C symbol as a text: `@link::name(\"symbol\")`");
        return;
      }
      break;
    case annotations::Argument::kTargetList: {
      if (!a.text) {
        bad("takes target names as texts: `@meta::annotation(\"field\")`");
        return;
      }
      std::set<std::string> seen_targets;
      auto check_target = [&](const std::string& target_text) {
        bool known = false;
        for (const auto choice : entry->choices) {
          if (target_text == choice) {
            known = true;
            break;
          }
        }
        if (!known) {
          std::string list;
          for (const auto choice : entry->choices) {
            list += (list.empty() ? "\"" : ", \"") + std::string(choice) + "\"";
          }
          bad("takes target names from " + list + ", not \"" + target_text +
              "\"");
          return false;
        }
        if (!seen_targets.insert(target_text).second) {
          bad("repeated target \"" + target_text + "\"");
          return false;
        }
        return true;
      };
      if (!check_target(*a.text)) {
        return;
      }
      for (const auto& more : a.more_texts) {
        if (!check_target(more)) {
          return;
        }
      }
      break;
    }
    case annotations::Argument::kTagList: {
      if (!a.text) {
        bad("takes tag names as texts: `@test::tag(\"slow\")`");
        return;
      }
      std::set<std::string> seen_tags;
      auto check_tag = [&](const std::string& tag_text) {
        if (tag_text.empty() || tag_text.size() > 64) {
          bad("takes tag names of 1-64 ASCII characters (`a-z`, `A-Z`, `0-9`, "
              "`_`, `.`, "
              "`-`)");
          return false;
        }
        for (char raw_ch : tag_text) {
          const auto ch = static_cast<unsigned char>(raw_ch);
          const bool ok_ch =
              (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
          if (!ok_ch) {
            bad("invalid tag \"" + tag_text +
                "\": use ASCII `a-z`, `A-Z`, `0-9`, `_`, `.`, `-`");
            return false;
          }
        }
        if (!seen_tags.insert(tag_text).second) {
          bad("repeated tag \"" + tag_text + "\"");
          return false;
        }
        return true;
      };
      if (!check_tag(*a.text)) {
        return;
      }
      for (const auto& more : a.more_texts) {
        if (!check_tag(more)) {
          return;
        }
      }
      break;
    }
  }
  builtins_.push_back(std::move(a));
}

void Parser::ParseUserAnnotation(const Token& start, const Token& first) {
  if (!At("::")) {
    Fail("E0801",
         "user annotations must be qualified (`@module::Name`), not '@" +
             first.text + "'",
         {start.span.m_Start, first.span.m_End});
    return;
  }
  UserAnnotation ua;
  ua.path = first.text;
  ua.segment_spans.push_back(first.span);
  size_t segments = 1;
  while (At("::")) {
    Take();
    auto seg = ParseIdentifier();
    if (stopped_) {
      return;
    }
    ua.path += '.' + seg.text;
    ua.segment_spans.push_back(seg.span);
    ++segments;
  }
  ua.path_span = {first.span.m_Start, ua.segment_spans.back().m_End};
  if (At("(")) {
    Fail("E0802",
         "user annotation values use struct initializer syntax `@" + ua.path +
             " { field: value }`, not positional `(...)`",
         Peek().span);
    return;
  }
  std::shared_ptr<Expr> init;
  {
    AstArenaPauseGuard pause;
    init = std::make_shared<Expr>();
    init->kind = Expr::Initializer;
    init->text = ua.path;
    init->module_segments = segments - 1;
    init->span = {start.span.m_Start, ua.path_span.m_End};
    if (Eat("{")) {
      ParseInitializer(*init);
      if (stopped_) {
        return;
      }
      ua.span = {start.span.m_Start, init->span.m_End};
    } else {
      init->rest_defaults = true;
      ua.span = {start.span.m_Start, ua.path_span.m_End};
    }
  }
  ua.init = std::move(init);
  user_annotations_.push_back(std::move(ua));
}

void Parser::AttachBuiltins(std::vector<BuiltinAnnotation>& into,
                            unsigned target) {
  if (stopped_) {
    return;
  }
  for (const auto& a : builtins_) {
    const auto* entry = annotations::Find(a.space, a.name);
    if ((entry->targets & target) == 0) {
      Fail("E0801",
           DirectiveName(a) + " attaches to " + std::string(entry->attaches),
           a.span);
      return;
    }
  }
  // D695: a valid directive whose engine has not landed is refused, never
  // ignored.
  for (const auto& a : builtins_) {
    const auto* entry = annotations::Find(a.space, a.name);
    if ((entry->effective & target) == 0) {
      Fail("E0901",
           "'" + DirectiveName(a) + "' parsed but has no layout effect yet",
           a.span);
      return;
    }
    if (a.space == "layout" && a.name == "gpu" && a.text &&
        *a.text == "hlsl_cbuffer") {
      Fail("E0901",
           "'@layout::gpu(\"hlsl_cbuffer\")' parsed but has no layout effect "
           "yet",
           a.span);
      return;
    }
  }
  into = std::move(builtins_);
  builtins_.clear();
}

void Parser::RefuseUnattached() {
  if (stopped_) {
    return;
  }
  if (!builtins_.empty()) {
    const auto& a = builtins_.front();
    Fail("E0801",
         DirectiveName(a) +
             " does not attach to this declaration; it attaches to " +
             std::string(annotations::Find(a.space, a.name)->attaches),
         a.span);
    return;
  }
  if (!user_annotations_.empty()) {
    const auto& ua = user_annotations_.front();
    Fail("E0801",
         "user annotation '@" + ua.path +
             "' does not attach to this declaration; user annotations attach "
             "to struct, "
             "enum, field, variant, or fn declarations",
         ua.span);
  }
}

bool Parser::UserAnnotationAttachable() const {
  size_t at_token = position_;
  if (at_token < tokens_.size() && tokens_[at_token].text == "pub") {
    ++at_token;
    if (at_token + 2 < tokens_.size() && tokens_[at_token].text == "(" &&
        (tokens_[at_token + 1].text == "pkg" ||
         tokens_[at_token + 1].text == "std") &&
        tokens_[at_token + 2].text == ")") {
      at_token += 3;
    }
  }
  if (at_token >= tokens_.size()) {
    return false;
  }
  if ((tokens_[at_token].text == "extern" ||
       tokens_[at_token].text == "export") &&
      at_token + 2 < tokens_.size() && Agni::ParseAbi(tokens_[at_token + 1].text) &&
      (tokens_[at_token + 2].text == "fn" ||
       (tokens_[at_token + 2].text == "unsafe" &&
        at_token + 3 < tokens_.size() && tokens_[at_token + 3].text == "fn"))) {
    return true;
  }
  // `[reflect] [linear] [ref] [c] struct` or `[linear] [ref] enum`
  size_t s_tok = at_token;
  if (s_tok < tokens_.size() && tokens_[s_tok].text == "reflect") {
    ++s_tok;
  }
  if (s_tok < tokens_.size() && tokens_[s_tok].text == "linear") {
    ++s_tok;
  }
  if (s_tok < tokens_.size() && tokens_[s_tok].text == "ref") {
    ++s_tok;
  }
  if (s_tok < tokens_.size() && tokens_[s_tok].text == "c" &&
      s_tok + 1 < tokens_.size() && tokens_[s_tok + 1].text == "struct") {
    ++s_tok;
  }
  if (s_tok < tokens_.size() &&
      (tokens_[s_tok].text == "struct" || tokens_[s_tok].text == "enum")) {
    return true;
  }
  // `[const] [async|gen] [unsafe] fn`
  size_t f_tok = at_token;
  if (f_tok < tokens_.size() && tokens_[f_tok].text == "const") {
    ++f_tok;
  }
  if (f_tok < tokens_.size() && tokens_[f_tok].text == "async") {
    ++f_tok;
    if (f_tok < tokens_.size() && tokens_[f_tok].text == "gen") {
      ++f_tok;
    }
  } else if (f_tok < tokens_.size() && tokens_[f_tok].text == "gen") {
    ++f_tok;
  }
  if (f_tok < tokens_.size() && tokens_[f_tok].text == "unsafe") {
    ++f_tok;
  }
  return f_tok < tokens_.size() && tokens_[f_tok].text == "fn";
}

bool Parser::DirectiveAttachable() const {
  if (!builtins_.empty() && std::ranges::all_of(builtins_, [](const auto& a) {
        return a.space == "lint" && a.name == "deprecated";
      })) {
    if (UserAnnotationAttachable()) {
      return true;
    }
    size_t at_token = position_;
    if (at_token < tokens_.size() && tokens_[at_token].text == "pub") {
      ++at_token;
      if (at_token + 2 < tokens_.size() && tokens_[at_token].text == "(" &&
          (tokens_[at_token + 1].text == "pkg" ||
           tokens_[at_token + 1].text == "std") &&
          tokens_[at_token + 2].text == ")") {
        at_token += 3;
      }
    }
    if (at_token >= tokens_.size()) {
      return false;
    }
    if ((tokens_[at_token].text == "extern" ||
         tokens_[at_token].text == "export") &&
        at_token + 2 < tokens_.size() &&
        Agni::ParseAbi(tokens_[at_token + 1].text) &&
        (tokens_[at_token + 2].text == "let" ||
         tokens_[at_token + 2].text == "var" ||
         tokens_[at_token + 2].text == "fn" ||
         tokens_[at_token + 2].text == "unsafe")) {
      return true;
    }
    const auto& word = tokens_[at_token].text;
    const bool c_decl = word == "c" && at_token + 1 < tokens_.size() &&
                        (tokens_[at_token + 1].text == "struct" ||
                         tokens_[at_token + 1].text == "union" ||
                         tokens_[at_token + 1].text == "enum" ||
                         tokens_[at_token + 1].text == "opaque");
    const bool unsafe_iface = word == "unsafe" &&
                              at_token + 1 < tokens_.size() &&
                              tokens_[at_token + 1].text == "interface";
    return word == "const" || word == "type" || word == "distinct" ||
           word == "interface" || word == "static" || word == "thread_local" ||
           word == "let" || word == "var" || c_decl || unsafe_iface;
  }
  if (std::ranges::any_of(builtins_, [](const auto& a) {
        return a.space == "task" || a.space == "codegen";
      })) {
    // Includes `pub(pkg) fn` / `async fn` / `const fn`. Function parsers
    // validate details.
    return UserAnnotationAttachable();
  }
  size_t at_token = position_;
  if (at_token < tokens_.size() && tokens_[at_token].text == "pub") {
    ++at_token;
  }
  // L-7 slice 2: `@layout::..` on a `reflect struct` / `reflect c struct`
  // (dylib tables).
  if (at_token + 1 < tokens_.size() && tokens_[at_token].text == "reflect" &&
      (tokens_[at_token + 1].text == "struct" ||
       tokens_[at_token + 1].text == "c")) {
    ++at_token;
  }
  if (at_token >= tokens_.size()) {
    return false;
  }
  // R6a.7 slice 4: `extern C let / var` takes `@link::dllimport`; R6a.8:
  // `extern` / `export C fn` and `extern C let / var` take `@link::name`.
  if ((tokens_[at_token].text == "extern" ||
       tokens_[at_token].text == "export") &&
      at_token + 2 < tokens_.size() && Agni::ParseAbi(tokens_[at_token + 1].text) &&
      (tokens_[at_token + 2].text == "let" ||
       tokens_[at_token + 2].text == "var" ||
       tokens_[at_token + 2].text == "fn" ||
       tokens_[at_token + 2].text == "unsafe")) {
    return true;
  }
  const auto& word = tokens_[at_token].text;
  const bool c_record = word == "c" && at_token + 1 < tokens_.size() &&
                        (tokens_[at_token + 1].text == "struct" ||
                         tokens_[at_token + 1].text == "union");
  // D780: `[pub] ref struct` takes `@runtime::lang_item`.
  const bool ref_record = word == "ref" && at_token + 1 < tokens_.size() &&
                          tokens_[at_token + 1].text == "struct";
  // LC5: `[pub] unsafe interface` (`Region`, `StableList`) takes
  // `@runtime::lang_item`.
  const bool unsafe_iface = word == "unsafe" && at_token + 1 < tokens_.size() &&
                            tokens_[at_token + 1].text == "interface";
  // SA.6 slice 3: `[pub] [unsafe] fn` takes `@runtime::builtin`.
  const bool function =
      word == "fn" || (word == "unsafe" && at_token + 1 < tokens_.size() &&
                       tokens_[at_token + 1].text == "fn");
  if (at_token == position_ && tokens_[at_token].text == "test" &&
      at_token + 1 < tokens_.size() &&
      tokens_[at_token + 1].kind == Token::kText &&
      !tokens_[at_token + 1].text.empty() &&
      tokens_[at_token + 1].text.front() == '"') {
    return true;
  }
  // H4.3: `[pub] static NAME: T = init;` takes the Static directives.
  return word == "struct" || word == "enum" || word == "interface" ||
         word == "let" || word == "var" || word == "static" ||
         word == "thread_local" || c_record || ref_record || unsafe_iface ||
         function;
}

std::vector<BuiltinAnnotation> Parser::ParseFieldBuiltins(
    bool gpu_record, bool c_record, bool allow_user,
    std::vector<UserAnnotation>* field_users) {
  auto conditions = ParseTargetAnnotations();
  if (stopped_) {
    return {};
  }
  if (!conditions.empty()) {
    Fail("E0122",
         "target annotations attach to top-level imports and declarations",
         conditions.front().span);
    return {};
  }
  std::vector<BuiltinAnnotation> result;
  AttachBuiltins(result, annotations::kField |
                             (gpu_record ? annotations::kGpuField : 0U) |
                             (c_record ? annotations::kCField : 0U));
  if (stopped_) {
    return {};
  }
  if (field_users && allow_user) {
    AttachUserAnnotations(*field_users);
  } else {
    RefuseUnattached();
    if (stopped_) {
      return {};
    }
  }
  return result;
}

std::vector<UserAnnotation> Parser::ParseVariantFieldAnnotations() {
  auto conditions = ParseTargetAnnotations();
  if (stopped_) {
    return {};
  }
  if (!conditions.empty()) {
    Fail("E0122",
         "target annotations attach to top-level imports and declarations",
         conditions.front().span);
    return {};
  }
  if (!builtins_.empty()) {
    RefuseUnattached();
    if (stopped_) {
      return {};
    }
  }
  std::vector<UserAnnotation> result;
  AttachUserAnnotations(result);
  return result;
}

std::vector<TargetPredicate> Parser::ParseTargetAnnotations() {
  std::vector<TargetPredicate> result;
  if (stopped_) {
    return result;
  }
  while (At("@")) {
    if (IsAtImportCAt(position_)) {
      break;
    }
    Take();
    auto start = tokens_[position_ - 1];
    Mark(start, SyntaxLayout::kPrefix);
    auto space = ParseIdentifier();
    if (stopped_) {
      return {};
    }
    if (space.text == "deprecated" && !At("::")) {
      ParseBuiltinAnnotation(start, space, true);
      if (stopped_) {
        return {};
      }
      continue;
    }
    // H5.3b: `@build::feature("x")` / `@build::profile("x")` / `@build::test`
    // are conditions; other `@build::` directives stay built-in annotations.
    const bool build_condition = space.text == "build" && At("::") &&
                                 position_ + 1 < tokens_.size() &&
                                 (tokens_[position_ + 1].text == "feature" ||
                                  tokens_[position_ + 1].text == "profile" ||
                                  tokens_[position_ + 1].text == "test");
    if (space.text != "target" && !build_condition) {
      // Reserve only these spellings. A user module named task/lint may still
      // define annotations with other names.
      if (annotations::ReservedNamespace(space.text) ||
          ((space.text == "task" || space.text == "lint") && At("::") &&
           position_ + 1 < tokens_.size() &&
           (position_ + 2 >= tokens_.size() ||
            tokens_[position_ + 2].text != "::") &&
           annotations::Find(space.text, tokens_[position_ + 1].text))) {
        ParseBuiltinAnnotation(start, space);
      } else {
        ParseUserAnnotation(start, space);
      }
      if (stopped_) {
        return {};
      }
      continue;
    }
    Need("::");
    if (stopped_) {
      return {};
    }
    if (build_condition) {
      auto name = Take();
      result.push_back(ConditionLeaf(start, "build::" + name.text));
    } else {
      result.push_back(ConditionTerm(start));
    }
    if (stopped_) {
      return {};
    }
  }
  return result;
}

TargetPredicate Parser::ConditionTerm(const Token& start) {
  Guard guard(*this);
  if (!guard) {
    return {};
  }
  auto name = ParseIdentifier();
  if (stopped_) {
    return {};
  }
  std::string predicate = name.text;
  if (predicate == "build" && At("::")) {
    Need("::");
    predicate += "::" + ParseIdentifier().text;
    if (stopped_) {
      return {};
    }
  }
  if (predicate != "any" && predicate != "all" && predicate != "not") {
    return ConditionLeaf(start, predicate, name.span);
  }
  TargetPredicate node;
  node.kind = predicate == "any"   ? TargetPredicate::Any
              : predicate == "all" ? TargetPredicate::All
                                   : TargetPredicate::Not;
  node.predicate = predicate;
  auto lparen = Need("(");
  if (stopped_) {
    return {};
  }
  Mark(lparen, SyntaxLayout::kTight);
  if (!At(")")) {
    do {
      node.children.push_back(ConditionTerm(Peek()));
      if (stopped_) {
        return {};
      }
    } while (Eat(","));
  }
  auto end = Need(")");
  if (stopped_) {
    return {};
  }
  node.span = {start.span.m_Start, end.span.m_End};
  if (node.children.empty() ||
      (node.kind == TargetPredicate::Not && node.children.size() != 1)) {
    Fail("E0122",
         node.kind == TargetPredicate::Not
             ? "@target::not takes exactly one condition"
             : "@target::" + predicate + " takes at least one condition",
         node.span);
    return {};
  }
  return node;
}

TargetPredicate Parser::ConditionLeaf(const Token& start,
                                      const std::string& predicate,
                                      std::optional<Span> name_span) {
  if (!condition_predicate(predicate)) {
    Fail("E0120", "unknown built-in target predicate '" + predicate + "'",
         name_span.value_or(start.span));
    return {};
  }
  if (predicate == "build::test") {
    if (At("(")) {
      Fail("E0122", "@build::test does not take arguments", Peek().span);
      return {};
    }
    return {predicate, "", {start.span.m_Start, tokens_[position_ - 1].span.m_End}};
  }
  auto lparen = Need("(");
  if (stopped_) {
    return {};
  }
  Mark(lparen, SyntaxLayout::kTight);
  if (Peek().kind != Token::kText) {
    Fail("E0122", "target predicates require one compile-time string literal",
         Peek().span);
    return {};
  }
  auto argument = Take();
  std::string value;
  if (!TryDecodeText(source_, argument, value)) {
    stopped_ = true;
    return {};
  }
  auto end = Need(")");
  if (stopped_) {
    return {};
  }
  if (!target_predicate_value(predicate, value)) {
    Fail("E0121",
         "invalid value '" + value + "' for " +
             (predicate.starts_with("build::") ? "@" : "@target::") + predicate,
         argument.span);
    return {};
  }
  return {predicate, std::move(value), {start.span.m_Start, end.span.m_End}};
}

}  // namespace Agni::syntax_internal
