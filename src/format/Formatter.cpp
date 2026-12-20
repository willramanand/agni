#include "format/Formatter.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <expected>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/ast.h"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace Agni {
namespace {
using Role = SyntaxLayout::Role;
struct Item {
  std::string text;
  Span span;
  Role role = SyntaxLayout::kNone;
  Token::Kind kind = Token::kSymbol;
  bool comment = false, line_comment = false, statement_end = false;
  char arm_layout =
      0;  // an `if` expression arm (IfArm): 0 undecided, 1 one line, 2 broken
};
struct Syntax {
  SyntaxLayout layout;
  std::vector<Trivia> trivia;
  std::vector<size_t> statement_ends;
};
void StatementEnds(const Stmt& statement, std::vector<size_t>& ends);
void ExpressionEnds(const Expr& expression, std::vector<size_t>& ends) {
  for (const auto& argument : expression.args) {
    ExpressionEnds(*argument, ends);
  }
  for (const auto& arm : expression.arms) {
    if (arm->expr) {
      ExpressionEnds(*arm->expr, ends);
    }
    if (arm->body) {
      StatementEnds(*arm->body, ends);
    }
  }
}
void StatementEnds(const Stmt& statement, std::vector<size_t>& ends) {
  if (statement.kind == Stmt::Match && !statement.if_let_pattern) {
    ends.push_back(statement.expr->span.end);
  }
  for (const auto& child : statement.statements) {
    StatementEnds(*child, ends);
  }
  for (const auto* child : {statement.body.get(), statement.otherwise.get(),
                            statement.init.get(), statement.increment.get()}) {
    if (child) {
      StatementEnds(*child, ends);
    }
  }
  for (const auto* expression : {statement.expr.get(), statement.place.get(),
                                 statement.condition.get()}) {
    if (expression) {
      ExpressionEnds(*expression, ends);
    }
  }
}
std::optional<Syntax> ParseSyntax(Source& source) {
  Syntax result;
  Module module;
  if (!TryValidateLexParse(source, &result.trivia, {.layout = &result.layout},
                           module) ||
      !source.diagnostics.empty()) {
    return std::nullopt;
  }
  for (const auto& function : module.functions) {
    StatementEnds(*function.body, result.statement_ends);
  }
  for (const auto& interface : module.interfaces) {
    for (const auto& requirement : interface.requirements) {
      if (requirement.body) {
        StatementEnds(*requirement.body, result.statement_ends);
      }
    }
  }
  for (const auto& constant : module.constants) {
    ExpressionEnds(*constant.expr, result.statement_ends);
  }
  auto annotation_ends = [&](const auto& declarations) {
    for (const auto& declaration : declarations) {
      if constexpr (requires { declaration.target_conditions; }) {
        for (const auto& condition : declaration.target_conditions) {
          result.statement_ends.push_back(condition.span.end);
        }
      }
      if constexpr (requires { declaration.annotations; }) {
        for (const auto& annotation : declaration.annotations) {
          result.statement_ends.push_back(annotation.span.end);
        }
      }
      if constexpr (requires { declaration.user_annotations; }) {
        for (const auto& annotation : declaration.user_annotations) {
          result.statement_ends.push_back(annotation.span.end);
        }
      }
    }
  };
  for (const auto& condition : module.target_conditions) {
    result.statement_ends.push_back(
        condition.span.end);  // RF1.b: before `module`
  }
  annotation_ends(module.imports);
  annotation_ends(module.functions);
  annotation_ends(module.structures);
  for (const auto& structure : module.structures) {
    annotation_ends(structure.fields);
  }
  annotation_ends(module.enumerations);
  for (const auto& enumeration : module.enumerations) {
    for (const auto& variant : enumeration.variants) {
      // H5.4b: a gated variant keeps its conditions on the variant's line (no
      // end).
      for (const auto& annotation : variant.user_annotations) {
        result.statement_ends.push_back(annotation.span.end);
      }
      if (variant.discriminant) {
        ExpressionEnds(*variant.discriminant, result.statement_ends);
      }
      for (const auto& field : variant.fields) {
        for (const auto& annotation : field.user_annotations) {
          result.statement_ends.push_back(annotation.span.end);
        }
      }
    }
  }
  annotation_ends(module.constants);
  annotation_ends(module.globals);
  annotation_ends(module.aliases);
  // D-C85: interfaces too (an interface without methods has no function to
  // carry them).
  annotation_ends(module.interfaces);
  // IS1 C2: `@target::os(..) u32 impl Hash;` and `type T.Name = X;` items. List
  // items share their struct's annotations (already ended above), so only
  // statements add theirs.
  for (const auto& conformance : module.conformances) {
    if (conformance.statement) {
      for (const auto& condition : conformance.target_conditions) {
        result.statement_ends.push_back(condition.span.end);
      }
    }
  }
  annotation_ends(module.associated_definitions);
  // c-static-assert-ed4: an annotated static_assert item breaks after its
  // annotation too.
  annotation_ends(module.static_asserts);
  for (const auto& global : module.globals) {
    if (global.initializer) {  // null for `extern C let / var`
      ExpressionEnds(*global.initializer, result.statement_ends);
    }
  }
  std::sort(result.statement_ends.begin(), result.statement_ends.end());
  return result;
}
size_t Columns(const std::string& text) {
  return static_cast<size_t>(
      std::count_if(text.begin(), text.end(), [](char c) {
        return (static_cast<unsigned char>(c) & 0xc0) != 0x80 && c != '\r';
      }));
}
// Comment bytes as kept in the output. A line comment ends before its line
// terminator, so the
// `\r` of a CRLF end is not part of it (it would otherwise survive an `lf`
// rewrite); block comments are kept byte-for-byte, embedded line ends included.
std::string CommentText(const Source& source, const Trivia& trivia) {
  auto text = source.text.substr(trivia.span.start,
                                 trivia.span.end - trivia.span.start);
  if (trivia.kind == Trivia::kLineComment) {
    while (!text.empty() && text.back() == '\r') {
      text.pop_back();
    }
  }
  return text;
}
// D206: the first line end outside block comments decides `auto`; no line end
// means LF.
FormatOptions::Newline DetectNewline(const Source& source,
                                     const Syntax& syntax) {
  for (const auto& trivia : syntax.trivia) {
    size_t end = std::string::npos;
    if (trivia.kind == Trivia::kWhitespace) {
      end = source.text.find('\n', trivia.span.start);
      if (end >= trivia.span.end) {
        end = std::string::npos;
      }
    } else if (trivia.kind == Trivia::kLineComment &&
               trivia.span.end < source.text.size()) {
      end = trivia.span.end;  // the lexer stops a line comment at the '\n'
    }
    if (end != std::string::npos) {
      return end > 0 && source.text[end - 1] == '\r' ? FormatOptions::kCrlf
                                                     : FormatOptions::kLf;
    }
  }
  return FormatOptions::kLf;
}
class Writer {
  const FormatOptions& options_;
  std::string output_;
  size_t column_ = 0, pending_lines_ = 0,
         line_ends_ = 0;  // line_ends: terminators closing output
  bool pending_space_ = false;
  std::optional<FormatError> error_;
  bool Budget(size_t extra) {
    if (error_) {
      return false;
    }
    if (extra > source_size_limit() - output_.size()) {
      error_.emplace("FMT0001", "formatted source would exceed " +
                                    source_size_limit_text() +
                                    "; source unchanged");
      return false;
    }
    return true;
  }
  void FlushLines() {
    if (error_) {
      return;
    }
    if (pending_lines_ && !output_.empty()) {
      const std::string_view ending =
          options_.newline == FormatOptions::kCrlf ? "\r\n" : "\n";
      if (line_ends_ < pending_lines_) {
        if (!Budget((pending_lines_ - line_ends_) * ending.size())) {
          return;
        }
        for (size_t i = line_ends_; i < pending_lines_; ++i) {
          output_ += ending;
        }
        line_ends_ = pending_lines_;
      }
      column_ = 0;
    }
    pending_lines_ = 0;
  }

  size_t depth_ = 0;

 public:
  void Indent() { ++depth_; }
  void Unindent() { --depth_; }
  explicit Writer(const FormatOptions& options) : options_(options) {}
  void Space() { pending_space_ = true; }
  void Tight() { pending_space_ = false; }
  void Line(size_t count = 1) {
    pending_lines_ = std::max(pending_lines_, count);
    pending_space_ = false;
  }
  void AttachComment() {
    if (pending_lines_ == 1 && !output_.empty() && output_.back() != '\n') {
      pending_lines_ = 0;
    }
    Space();
  }
  bool Fits(size_t length) const {
    const size_t start = pending_lines_ || column_ == 0
                             ? depth_ * options_.indent_width
                             : column_ + (pending_space_ ? 1 : 0);
    return start + length <= options_.line_width;
  }
  bool StartsLine() const { return pending_lines_ || column_ == 0; }
  bool HasError() const { return error_.has_value(); }
  void Write(const std::string& text) {
    if (error_) {
      return;
    }
    FlushLines();
    if (error_) {
      return;
    }
    if (column_ == 0) {
      if (!Budget(options_.use_tabs ? depth_
                                    : depth_ * options_.indent_width)) {
        return;
      }
      output_.append(
          options_.use_tabs ? depth_ : depth_ * options_.indent_width,
          options_.use_tabs ? '\t' : ' ');
      column_ = depth_ * options_.indent_width;
    } else if (pending_space_ && !output_.empty() && output_.back() != ' ' &&
               output_.back() != '\t') {
      if (!Budget(1)) {
        return;
      }
      output_ += ' ';
      ++column_;
    }
    pending_space_ = false;
    if (!Budget(text.size())) {
      return;
    }
    output_ += text;
    line_ends_ = 0;
    const auto newline = text.find_last_of('\n');
    column_ = newline == std::string::npos ? column_ + Columns(text)
                                           : Columns(text.substr(newline + 1));
  }
  std::expected<std::string, FormatError> Finish() {
    Line();
    FlushLines();
    if (error_) {
      return std::unexpected(*error_);
    }
    return std::move(output_);
  }
};
bool SpaceBetween(const Item* previous, const Item& current) {
  if (!previous) {
    return false;
  }
  const auto& left = previous->text;
  const auto& right = current.text;
  if (right == "," || right == ";" || right == ":" || right == "::" ||
      current.role == SyntaxLayout::kSuffix ||
      current.role == SyntaxLayout::kAngleClose) {
    return false;
  }
  // Ranges are tight everywhere (Rust-like): match value ranges `'a'..='z'`,
  // `-128..=-1`, and any other `..` / `..=` (slice ranges once they parse)
  // print `a..b`, never `a .. b`.
  if (left == ".." || left == "..=" || right == ".." || right == "..=") {
    return false;
  }
  if (right == "." && current.role != SyntaxLayout::kPrefix) {
    return previous->kind == Token::kNumber;
  }
  if (left == "." || left == "::" || left == "(" || left == "[" ||
      previous->role == SyntaxLayout::kAngleOpen) {
    return false;
  }
  if (previous->role == SyntaxLayout::kPrefix) {
    return left == "&" && right == "&";
  }
  if (current.role == SyntaxLayout::kAngleOpen) {
    return left == "for";
  }
  if (right == "(") {
    if (current.role == SyntaxLayout::kTight) {
      return false;
    }
    if (current.role == SyntaxLayout::kControl &&
        previous->role == SyntaxLayout::kAngleClose) {
      return false;
    }
    if (current.role == SyntaxLayout::kList) {
      if (left == ")" || left == "]" ||
          previous->role == SyntaxLayout::kAngleClose) {
        return false;
      }
      if (previous->kind == Token::kFloatNumber && !left.empty() &&
          (std::isalpha(static_cast<unsigned char>(left.back())) ||
           left.back() == '_')) {
        return false;
      }
      if (previous->kind != Token::kWord) {
        return true;
      }
      static constexpr std::array<std::string_view, 17> kSpacedWords{
          "let",   "var",  "return", "match", "in",    "discard",
          "defer", "move", "try",    "await", "spawn", "else",
          "as",    "if",   "while",  "for",   "fails"};
      return std::find(kSpacedWords.begin(), kSpacedWords.end(), left) !=
             kSpacedWords.end();
    }
    return true;
  }
  // Array suffixes and indexes attach to their operand; array literals are
  // spaced operands.
  if (right == "[") {
    return current.role != SyntaxLayout::kTight;
  }
  return true;
}
class Formatter {
  const Source& source_;
  const FormatOptions& options_;
  std::vector<Item> items_;
  std::vector<size_t> closing_;
  std::set<size_t> extra_commas_;
  Writer out_;
  std::optional<FormatError> init_error_;
  bool Hard(Role role) const {
    return role == SyntaxLayout::kBlock || role == SyntaxLayout::kMembers ||
           role == SyntaxLayout::kEnum || role == SyntaxLayout::kMatch;
  }
  bool Opening(const Item& item) const {
    return !item.comment &&
           (item.text == "(" || item.text == "{" || item.text == "[" ||
            item.role == SyntaxLayout::kAngleOpen);
  }
  bool NewlineBetween(size_t left, size_t right, size_t minimum = 1) const {
    const auto gap = std::string_view(source_.text).substr(left, right - left);
    return static_cast<size_t>(std::count(gap.begin(), gap.end(), '\n')) >=
           minimum;
  }
  std::optional<size_t> FlatWidth(size_t begin, size_t end) const {
    size_t length = 2;
    for (size_t i = begin + 1; i < end; ++i) {
      const auto& item = items_[i];
      if (item.line_comment || item.statement_end ||
          item.text.find('\n') != std::string::npos ||
          (item.comment &&
           (NewlineBetween(items_[i - 1].span.end, item.span.start) ||
            NewlineBetween(item.span.end, items_[i + 1].span.start))) ||
          (Opening(item) && Hard(item.role) && closing_[i] > i + 1)) {
        return {};
      }
      length += Columns(item.text) + 1;
    }
    return length;
  }
  bool HasTopLevelComma(size_t begin, size_t end) const {
    for (size_t i = begin + 1; i < end; ++i) {
      if (Opening(items_[i])) {
        i = closing_[i];
      } else if (!items_[i].comment && items_[i].text == ",") {
        return true;
      }
    }
    return false;
  }
  bool HasTopLevelLogicalOp(size_t begin, size_t end) const {
    for (size_t i = begin + 1; i < end; ++i) {
      if (Opening(items_[i])) {
        i = closing_[i];
      } else if (!items_[i].comment &&
                 (items_[i].text == "&&" || items_[i].text == "||")) {
        return true;
      }
    }
    return false;
  }
  bool ForControlHeader(size_t begin, size_t end) const {
    for (size_t i = begin + 1; i < end; ++i) {
      if (Opening(items_[i])) {
        i = closing_[i];
      } else if (!items_[i].comment && items_[i].text == ";") {
        return true;
      }
    }
    return false;
  }
  static bool LogicalContext(Role context) {
    return context == SyntaxLayout::kNone || context == SyntaxLayout::kBlock ||
           context == SyntaxLayout::kIfArm || context == SyntaxLayout::kControl;
  }
  size_t InlineTailWidth(size_t end, size_t limit_end, bool parent_multi,
                         Role parent_context) const {
    size_t tail = 0;
    const Item* prev = &items_[end];
    bool saw_comma_or_stop = false;
    for (size_t k = end + 1; k < limit_end; ++k) {
      const auto& item = items_[k];
      if (item.comment) {
        saw_comma_or_stop = true;
        break;
      }
      if (parent_multi && item.text == ",") {
        tail += 1;
        saw_comma_or_stop = true;
        break;
      }
      if (Opening(item) && Hard(item.role)) {
        if (options_.braces == FormatOptions::kAttached) {
          if (SpaceBetween(prev, item)) {
            ++tail;
          }
          tail += Columns(item.text);
        }
        saw_comma_or_stop = true;
        break;
      }
      if (SpaceBetween(prev, item)) {
        ++tail;
      }
      tail += Columns(item.text);
      prev = &item;
      if (item.text == ";" || item.statement_end ||
          (options_.wrapping == FormatOptions::kWidth &&
           LogicalContext(parent_context) &&
           (item.text == "&&" || item.text == "||"))) {
        saw_comma_or_stop = true;
        break;
      }
      if (Opening(item)) {
        const size_t nested_end = closing_[k];
        for (size_t m = k + 1; m <= nested_end && m < limit_end; ++m) {
          if (items_[m].comment || items_[m].statement_end ||
              items_[m].text.find('\n') != std::string::npos ||
              (Opening(items_[m]) && Hard(items_[m].role) &&
               closing_[m] > m + 1)) {
            return tail;
          }
          if (SpaceBetween(prev, items_[m])) {
            ++tail;
          }
          tail += Columns(items_[m].text);
          prev = &items_[m];
        }
        k = nested_end;
      }
    }
    if (!saw_comma_or_stop && parent_multi &&
        options_.commas == FormatOptions::kMultiline &&
        (parent_context == SyntaxLayout::kList ||
         parent_context == SyntaxLayout::kEnum)) {
      ++tail;
    }
    return tail;
  }
  size_t LogicalClauseWidth(size_t after_op, size_t limit_end,
                            bool parent_multi) const {
    size_t len = 0;
    const Item* prev = nullptr;
    for (size_t k = after_op + 1; k < limit_end; ++k) {
      const auto& item = items_[k];
      if (item.comment) {
        break;
      }
      if (item.text == "&&" || item.text == "||" || item.text == ";") {
        len += item.text == ";" ? 1 : (1 + Columns(item.text));
        break;
      }
      if (parent_multi && item.text == ",") {
        ++len;
        break;
      }
      if (Opening(item) && Hard(item.role)) {
        if (options_.braces == FormatOptions::kAttached) {
          if (prev && SpaceBetween(prev, item)) {
            ++len;
          }
          len += Columns(item.text);
        }
        break;
      }
      if (prev && SpaceBetween(prev, item)) {
        ++len;
      }
      len += Columns(item.text);
      prev = &item;
      if (item.statement_end) {
        break;
      }
      if (Opening(item)) {
        const size_t nested_end = closing_[k];
        if (const auto inner = FlatWidth(k, nested_end)) {
          len += *inner - Columns(item.text);
        } else {
          break;
        }
        k = nested_end;
        prev = &items_[nested_end];
      }
    }
    return len;
  }
  // D1122: the arms of the `if` expression chain whose first arm opens at
  // `first` (`if c { a } else if d { b } else { e }`) stay on one line when the
  // chain from that `{` to its last `}` fits and every arm is just its value;
  // otherwise every arm breaks.
  void IfChain(size_t first, size_t limit_end, bool parent_multi,
               Role parent_context) {
    std::vector<size_t> arms{first};
    size_t last = closing_[first];
    while (last + 2 < items_.size() && !items_[last + 1].comment &&
           items_[last + 1].text == "else") {
      size_t k = last + 2;
      while (k < items_.size() &&
             !(Opening(items_[k]) && items_[k].role == SyntaxLayout::kIfArm)) {
        k = Opening(items_[k]) ? closing_[k] + 1 : k + 1;
      }
      if (k >= items_.size()) {
        break;
      }
      arms.push_back(k);
      last = closing_[k];
    }
    // A statement in an arm (its `;`) breaks the chain.
    bool values = true;
    for (size_t k = first + 1; k < last && values; ++k) {
      values = items_[k].comment || items_[k].text != ";";
    }
    const auto width = values ? FlatWidth(first, last) : std::nullopt;
    const size_t tail =
        options_.wrapping == FormatOptions::kWidth
            ? InlineTailWidth(last, limit_end, parent_multi, parent_context)
            : 0;
    const char layout = width && out_.Fits(*width + tail) ? 1 : 2;
    for (const size_t arm : arms) {
      items_[arm].arm_layout = layout;
    }
  }
  bool Multiline(size_t begin, size_t end, size_t limit_end, bool parent_multi,
                 Role parent_context) const {
    if (end == begin + 1) {
      return false;
    }
    if (items_[begin].role == SyntaxLayout::kIfArm) {
      return items_[begin].arm_layout != 1;
    }
    if (Hard(items_[begin].role)) {
      return true;
    }
    auto width = FlatWidth(begin, end);
    if (!width) {
      return true;
    }
    const bool angle_wrappable =
        items_[begin].role == SyntaxLayout::kAngleOpen &&
        options_.wrapping == FormatOptions::kWidth &&
        HasTopLevelComma(begin, end);
    const bool control_wrappable =
        items_[begin].role == SyntaxLayout::kControl &&
        options_.wrapping == FormatOptions::kWidth &&
        !ForControlHeader(begin, end) && HasTopLevelLogicalOp(begin, end);
    if (items_[begin].role != SyntaxLayout::kList && !angle_wrappable &&
        !control_wrappable) {
      return false;
    }
    if (options_.wrapping == FormatOptions::kAlways) {
      return true;
    }
    if (options_.wrapping == FormatOptions::kPreserve) {
      return NewlineBetween(items_[begin].span.end, items_[end].span.start);
    }
    return !out_.Fits(
        *width + InlineTailWidth(end, limit_end, parent_multi, parent_context));
  }
  // `[value; count]` takes no trailing comma: its top level holds a `;`.
  bool RepeatLiteral(size_t begin, size_t end) const {
    for (size_t i = begin + 1; i < end; ++i) {
      if (Opening(items_[i])) {
        i = closing_[i];
      } else if (!items_[i].comment && items_[i].text == ";") {
        return true;
      }
    }
    return false;
  }
  void Suffix(size_t index, bool multi) {
    if (extra_commas_.contains(index)) {
      out_.Tight();
      out_.Write(",");
      if (multi) {
        out_.Line();
      }
    }
  }
  // A signature's `from a, b` (contextual `from`: not a field `from:`, a
  // binding or a call).
  bool BorrowSources(size_t i, size_t end, const Item* previous) const {
    if (items_[i].text != "from" || !previous || i + 1 >= end ||
        items_[i + 1].comment) {
      return false;
    }
    static constexpr std::array<std::string_view, 6> kNotBefore{
        "{", ",", "(", "let", "var", "."};
    static constexpr std::array<std::string_view, 7> kNotAfter{
        ":", "=", "(", ".", ",", ";", ")"};
    return std::find(kNotBefore.begin(), kNotBefore.end(), previous->text) ==
               kNotBefore.end() &&
           std::find(kNotAfter.begin(), kNotAfter.end(), items_[i + 1].text) ==
               kNotAfter.end();
  }
  void Render(size_t begin, size_t end, Role context, bool multi) {
    const Item* previous = nullptr;
    // IS1 C2: `struct S impl A, B {` / `u32 impl A, B;`: the conformance list's
    // commas stay on the head line (a top-level `,` otherwise breaks).
    bool conformance_head = false;
    bool expr_cont = false;
    for (size_t i = begin; i < end; ++i) {
      if (out_.HasError()) {
        return;
      }
      const auto& item = items_[i];
      // R4-14 (D949): `fn f(..): &T from a, b {` keeps its source list on the
      // head line too.
      if (!item.comment &&
          (item.text == "impl" || BorrowSources(i, end, previous))) {
        conformance_head = true;
      } else if (!item.comment && (item.text == ";" || item.text == "{")) {
        conformance_head = false;
      }
      if (multi && i > 0 && out_.StartsLine() &&
          NewlineBetween(items_[i - 1].span.end, item.span.start, 2)) {
        out_.Line(2);
      }
      if (item.comment) {
        if (i > 0 && !NewlineBetween(items_[i - 1].span.end, item.span.start)) {
          out_.AttachComment();
        } else {
          out_.Line();
        }
        out_.Write(item.text);
        if (item.line_comment || item.text.find('\n') != std::string::npos ||
            (i + 1 < items_.size() &&
             NewlineBetween(item.span.end, items_[i + 1].span.start))) {
          out_.Line();
        } else {
          out_.Space();
        }
        continue;
      }
      if (SpaceBetween(previous, item)) {
        out_.Space();
      }
      if (Opening(item)) {
        const size_t last = closing_[i];
        if (item.role == SyntaxLayout::kIfArm && item.arm_layout == 0) {
          IfChain(i, end, multi, context);
        }
        const bool wrapped = Multiline(i, last, end, multi, context);
        if ((Hard(item.role) ||
             (item.role == SyntaxLayout::kIfArm && wrapped)) &&
            options_.braces == FormatOptions::kNextLine) {
          out_.Line();
        }
        out_.Write(item.text);
        // D1104: an import group `a::{X, Y}` and receiver view `.{a, &b}` stay
        // tight.
        const bool padded =
            item.text == "{" && last > i + 1 &&
            !(previous && (previous->text == "::" || previous->text == "."));
        if (wrapped) {
          out_.Line();
          out_.Indent();
          if (options_.commas == FormatOptions::kMultiline &&
              (item.role == SyntaxLayout::kList ||
               item.role == SyntaxLayout::kEnum)) {
            size_t tail = last - 1;
            while (tail > i && items_[tail].comment) {
              --tail;
            }
            if (tail > i && items_[tail].text != "," &&
                items_[tail].text != "..." && !RepeatLiteral(i, last)) {
              extra_commas_.insert(tail);
            }
          }
        } else if (padded) {
          out_.Space();
        }
        Render(i + 1, last, item.role, wrapped);
        if (wrapped) {
          out_.Unindent();
          out_.Line();
        } else {
          out_.Tight();
          if (padded) {
            out_.Space();
          }
        }
        out_.Write(items_[last].text);
        Suffix(last, multi);
        if (item.role == SyntaxLayout::kBlock ||
            item.role == SyntaxLayout::kMembers ||
            item.role == SyntaxLayout::kEnum || items_[last].statement_end) {
          const auto next = last + 1 < end ? items_[last + 1].text : "";
          if (next != "else" && next != "," && next != ";" && next != ")") {
            out_.Line();
          }
        }
        previous = &items_[last];
        i = last;
        continue;
      }
      out_.Write(item.text);
      Suffix(i, multi);
      if (options_.wrapping == FormatOptions::kWidth &&
          LogicalContext(context) && (item.text == "&&" || item.text == "||") &&
          !out_.Fits(1 + LogicalClauseWidth(i, end, multi))) {
        if (!expr_cont) {
          out_.Indent();
          expr_cont = true;
        }
        out_.Line();
      } else if (item.text == ";") {
        if (expr_cont) {
          out_.Unindent();
          expr_cont = false;
        }
        // `for (init; condition; step)` and repeat literals `[value; count]`
        // stay on a line.
        if (context == SyntaxLayout::kControl ||
            context == SyntaxLayout::kList) {
          out_.Space();
        } else {
          out_.Line();
        }
      } else if (item.text == ",") {
        if (multi && context != SyntaxLayout::kControl && !conformance_head) {
          out_.Line();
        } else {
          out_.Space();
        }
      } else if (item.statement_end) {
        if (expr_cont) {
          out_.Unindent();
          expr_cont = false;
        }
        const auto next = i + 1 < end ? items_[i + 1].text : "";
        if (next != "else" && next != "," && next != ";" && next != ")") {
          out_.Line();
        }
      }
      previous = &item;
    }
    if (expr_cont) {
      out_.Unindent();
    }
  }

  // A pattern bound's `-` (parser pattern_literal) carries no Prefix role: mark
  // it when it starts a pattern alternative or range end, so `-5..=-1` is not
  // printed `- 5..=- 1`.
  void MarkPatternSigns() {
    const Item* before = nullptr;
    for (size_t i = 0; i < items_.size(); ++i) {
      auto& item = items_[i];
      if (item.comment) {
        continue;
      }
      if (item.text == "-" && item.role == SyntaxLayout::kNone && before &&
          (before->text == "..=" || before->text == ".." ||
           before->text == "|" || before->text == "," || before->text == "{" ||
           before->text == "(" || before->text == ":") &&
          i + 1 < items_.size() && items_[i + 1].kind == Token::kNumber) {
        item.role = SyntaxLayout::kPrefix;
      }
      before = &item;
    }
  }

 public:
  Formatter(const Source& source, const Syntax& syntax,
            const FormatOptions& options)
      : source_(source), options_(options), out_(options) {
    items_.reserve(syntax.layout.tokens.size() + syntax.trivia.size());
    for (const auto& token : syntax.layout.tokens) {
      items_.push_back({token.text, token.span,
                        syntax.layout.RoleAt(token.span.start), token.kind});
      items_.back().statement_end =
          std::binary_search(syntax.statement_ends.begin(),
                             syntax.statement_ends.end(), token.span.end);
    }
    for (const auto& trivia : syntax.trivia) {
      if (trivia.kind == Trivia::kLineComment ||
          trivia.kind == Trivia::kBlockComment) {
        items_.push_back({CommentText(source, trivia), trivia.span,
                          SyntaxLayout::kNone, Token::kSymbol, true,
                          trivia.kind == Trivia::kLineComment});
      }
    }
    std::sort(items_.begin(), items_.end(),
              [](const auto& left, const auto& right) {
                return left.span.start < right.span.start;
              });
    MarkPatternSigns();
    closing_.resize(items_.size());
    std::vector<size_t> stack;
    for (size_t i = 0; i < items_.size(); ++i) {
      if (Opening(items_[i])) {
        stack.push_back(i);
      } else if (!items_[i].comment &&
                 (items_[i].text == ")" || items_[i].text == "}" ||
                  items_[i].text == "]" ||
                  items_[i].role == SyntaxLayout::kAngleClose)) {
        if (stack.empty()) {
          init_error_.emplace("FMT0002", "formatter delimiter mismatch");
          return;
        }
        closing_[stack.back()] = i;
        stack.pop_back();
      }
    }
    if (!stack.empty()) {
      init_error_.emplace("FMT0002", "formatter unclosed delimiter");
    }
  }
  std::expected<std::string, FormatError> Run() {
    if (init_error_) {
      return std::unexpected(*init_error_);
    }
    Render(0, items_.size(), SyntaxLayout::kNone, true);
    auto text = out_.Finish();
    if (!text) {
      return std::unexpected(text.error());
    }
    return source_.text.starts_with("\xef\xbb\xbf") ? "\xef\xbb\xbf" + *text
                                                    : std::move(*text);
  }
};
std::vector<std::string> Signature(const Source& source, const Syntax& syntax) {
  std::vector<std::pair<size_t, std::string>> pieces;
  pieces.reserve(syntax.layout.tokens.size() + syntax.trivia.size());
  for (size_t i = 0; i < syntax.layout.tokens.size(); ++i) {
    const auto& token = syntax.layout.tokens[i];
    if (token.text == "," && i + 1 < syntax.layout.tokens.size() &&
        (syntax.layout.tokens[i + 1].text == ")" ||
         syntax.layout.tokens[i + 1].text == "}" ||
         syntax.layout.tokens[i + 1].text == "]")) {
      continue;
    }
    pieces.push_back(
        {token.span.start, std::to_string(token.kind) + ':' + token.text});
  }
  for (const auto& trivia : syntax.trivia) {
    if (trivia.kind != Trivia::kWhitespace) {
      pieces.push_back(
          {trivia.span.start, "trivia:" + CommentText(source, trivia)});
    }
  }
  std::sort(pieces.begin(), pieces.end());
  std::vector<std::string> result;
  result.reserve(pieces.size());
  for (const auto& piece : pieces) {
    result.push_back(piece.second);
  }
  return result;
}
FormatError RecordStop(Source& source, std::string code, std::string message,
                       Span span) {
  RecordFailure(source,
                Diagnostic{std::move(code), std::move(message), span,
                           source.locate(span)});
  return FormatError("FMT0003",
                     "source cannot be formatted safely; no edits applied");
}
}  // namespace
std::expected<std::string, FormatError> FormatSource(
    Source& source, const FormatOptions& options) {
  if (options.indent_width < 1 || options.indent_width > 16 ||
      options.line_width < 40 || options.line_width > 240 ||
      (options.braces != FormatOptions::kAttached &&
       options.braces != FormatOptions::kNextLine) ||
      (options.wrapping != FormatOptions::kWidth &&
       options.wrapping != FormatOptions::kPreserve &&
       options.wrapping != FormatOptions::kAlways) ||
      (options.commas != FormatOptions::kKeep &&
       options.commas != FormatOptions::kMultiline) ||
      (options.newline != FormatOptions::kAuto &&
       options.newline != FormatOptions::kLf &&
       options.newline != FormatOptions::kCrlf)) {
    return std::unexpected(
        RecordStop(source, "E0005", "invalid formatter configuration", {0, 0}));
  }
  auto original = ParseSyntax(source);
  if (!original) {
    return std::unexpected(FormatError(
        "FMT0003", "source cannot be formatted safely; no edits applied"));
  }
  // The output carries one line end everywhere outside comments, so the
  // reformat below
  // (`auto` again, on the output) picks the same one.
  auto resolve = [&](const Source& text, const Syntax& tree) {
    FormatOptions resolved = options;
    if (resolved.newline == FormatOptions::kAuto) {
      resolved.newline = DetectNewline(text, tree);
    }
    return resolved;
  };
  auto result = Formatter(source, *original, resolve(source, *original)).Run();
  if (!result) {
    return std::unexpected(result.error());
  }
  if (result->size() > source_size_limit()) {
    return std::unexpected(RecordStop(
        source, "E0002",
        "formatted source exceeds " + source_size_limit_text(), {0, 0}));
  }
  Source formatted{source.path, *result, {}};
  auto checked = ParseSyntax(formatted);
  if (!checked) {
    return std::unexpected(RecordStop(
        source, "F0001",
        "formatter could not reparse its output; source unchanged", {0, 0}));
  }
  if (Signature(source, *original) == Signature(formatted, *checked)) {
    auto reformat =
        Formatter(formatted, *checked, resolve(formatted, *checked)).Run();
    if (!reformat) {
      return std::unexpected(reformat.error());
    }
    if (*reformat == *result) {
      return std::move(*result);
    }
  }
  return std::unexpected(RecordStop(
      source, "F0001",
      "formatter cannot safely preserve this syntax; source unchanged",
      {0, 0}));
}
}  // namespace Agni
