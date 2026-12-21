// Hover on builtin types and keywords (c-lsp-interp, R3 best-editor bar): one
// table of short docs (size / align / range, one line each) with the manual
// section that explains them. Sizes are the 64-bit layouts every target uses
// today (manual ch. 3 "Scalar types").
#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "language/BuiltinRoles.hpp"
#include "language/LangItems.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "lsp/TextScan.hpp"
#include "model/Type.hpp"
#include "sema/NameLookup.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni::lsp {
namespace {
struct BuiltinDoc {
  std::string_view name, code, doc, chapter;
};
constexpr std::string_view kScalars = "03-types.md#scalar-types";
constexpr std::string_view kUnsafeChapter =
    "14-unsafe-raw-memory.md#unsafe-blocks-and-functions";
constexpr std::array<BuiltinDoc, 23> kBuiltinDocs = {{
    {"i8", "i8", "Signed 8-bit integer: 1 byte, align 1; -128 to 127.",
     kScalars},
    {"i16", "i16", "Signed 16-bit integer: 2 bytes, align 2; -32768 to 32767.",
     kScalars},
    {"i32", "i32",
     "Signed 32-bit integer: 4 bytes, align 4; -2147483648 to 2147483647.",
     kScalars},
    {"i64", "i64",
     "Signed 64-bit integer: 8 bytes, align 8; -9223372036854775808 to "
     "9223372036854775807.",
     kScalars},
    {"i128", "i128",
     "Signed 128-bit integer: 16 bytes, align 16; -2^127 to 2^127 - 1.",
     kScalars},
    {"u8", "u8", "Unsigned 8-bit integer: 1 byte, align 1; 0 to 255.",
     kScalars},
    {"u16", "u16", "Unsigned 16-bit integer: 2 bytes, align 2; 0 to 65535.",
     kScalars},
    {"u32", "u32",
     "Unsigned 32-bit integer: 4 bytes, align 4; 0 to 4294967295.", kScalars},
    {"u64", "u64",
     "Unsigned 64-bit integer: 8 bytes, align 8; 0 to 18446744073709551615.",
     kScalars},
    {"u128", "u128",
     "Unsigned 128-bit integer: 16 bytes, align 16; 0 to 2^128 - 1.", kScalars},
    {"isize", "isize",
     "Signed pointer-width integer: 8 bytes, align 8 (64-bit on every target "
     "today); range of "
     "`i64`.",
     kScalars},
    {"usize", "usize",
     "Unsigned pointer-width integer: 8 bytes, align 8 (64-bit on every target "
     "today); range of "
     "`u64`. Sizes, lengths and indexes.",
     kScalars},
    {"f32", "f32",
     "IEEE 754 binary32 float: 4 bytes, align 4; about 7 decimal digits.",
     "03-types.md#floating-point"},
    {"f64", "f64",
     "IEEE 754 binary64 float: 8 bytes, align 8; about 15-17 decimal digits.",
     "03-types.md#floating-point"},
    {"f16", "f16",
     "IEEE 754 binary16 float: 2 bytes, align 2; about 3 decimal digits, max "
     "65504. Each "
     "operation runs in f32 and rounds back once.",
     "03-types.md#floating-point"},
    {"bf16", "bf16",
     "bfloat16 (f32 range, 8-bit significand): 2 bytes, align 2; about 2 "
     "decimal digits. Each "
     "operation runs in f32 and rounds back once.",
     "03-types.md#floating-point"},
    {"bool", "bool", "`true` / `false`: 1 byte, align 1; not an integer.",
     "03-types.md#bool-and-comparisons"},
    {"char", "char",
     "One Unicode scalar value: 4 bytes, align 4; U+0000 to U+D7FF and U+E000 "
     "to U+10FFFF.",
     "03-types.md#char"},
    {"void", "void", "No result: size 0; only as a return type.", kScalars},
    {"never", "never",
     "The result type of a function that does not return: no value, a call "
     "ends the path.",
     "01-tour.md#control-flow"},
    {"unsafe", "unsafe",
     "Keyword: an `unsafe { }` block vouches for its raw-pointer operations; "
     "an `unsafe fn` is "
     "called only inside one.",
     kUnsafeChapter},
    {"raw", "&raw place / &raw mut place",
     "Keyword after `&`: the place's address as a raw pointer (`const T*` / "
     "`T*`); making it is "
     "safe, using it needs `unsafe`.",
     kUnsafeChapter},
    // H2.3b (D672-D677): the inferred `Plain` bound; hovered only in a bound
    // slot.
    {"Plain", "T: Plain",
     "Bound: every bit pattern of `T` is a valid value, so `bitcast`, "
     "`bytes_of`, `zeroed` and "
     "`read_from` are safe. Inferred, never implemented (`impl Plain` is "
     "E0832): integers, "
     "floats, sized arrays of Plain, and structs of Plain fields with no "
     "padding bytes and no "
     "destructor. Not Plain: `bool`, `char`, enums, pointers, references, "
     "owners, optionals, "
     "views, `Uninit<T>`. An instance that is not Plain is E0832; a `T: Plain` "
     "value is "
     "copyable.",
     "14-unsafe-raw-memory.md#plain-types-and-byte-operations"},
}};
constexpr std::string_view kPlainChapter =
    "14-unsafe-raw-memory.md#plain-types-and-byte-operations";
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): `std::memory` byte
// operations.
constexpr std::array<BuiltinDoc, 7> kByteOperationDocs = {{
    {"bitcast", "memory::bitcast<U>(v: T): U",
     "Rereads `v`'s bytes as `U`. Safe: both types Plain (E0832) and the same "
     "size (E0831).",
     kPlainChapter},
    {"transmute", "memory::transmute<U>(v: T): U",
     "Rereads `v`'s bytes as `U` for any equal-sized types (E0831); needs "
     "`unsafe { }` (E0830): "
     "the bytes must be a valid `U`. Prefer `bitcast` for Plain types.",
     kPlainChapter},
    {"bytes_of", "memory::bytes_of(v: &T): Slice<u8>",
     "Views a Plain `v` (E0832) as its bytes; the view borrows `v`.",
     kPlainChapter},
    {"bytes_of_mut", "memory::bytes_of_mut(v: &mut T): SliceMut<u8>",
     "Views a Plain `v` (E0832) as mutable bytes; the view borrows `v` "
     "mutably.",
     kPlainChapter},
    {"zeroed", "memory::zeroed<T>(): T",
     "An all-zero `T`; `T` must be Plain (E0832).", kPlainChapter},
    {"c_zeroed", "memory::c_zeroed<T>(): T",
     "An all-zero `T` for C out-structs: padding, nullable pointers and c "
     "enums are fine; "
     "non-null pointers, references and native enums are not (E0832).",
     kPlainChapter},
    {"read_from", "memory::read_from<T>(bytes: Slice<u8>, offset: usize): T",
     "Copies a Plain `T` (E0832) out of `bytes` at any `offset` (unaligned is "
     "fine); "
     "bounds-checked, past the end panics P0006.",
     kPlainChapter},
}};
const BuiltinDoc* ByteOperationDoc(std::string_view name) {
  for (const auto& doc : kByteOperationDocs) {
    if (doc.name == name) {
      return &doc;
    }
  }
  return nullptr;
}
// `Plain` at `index` sits in a generic bound slot: `<T: A + Plain>` / `<U, T:
// Plain>` (the bound list back to a `:` after a parameter name whose enclosing
// bracket is `<`).
bool PlainBoundSlot(const std::vector<Token>& tokens, size_t index) {
  int depth = 0;
  size_t colon = 0;
  bool found = false;
  for (size_t i = index; i-- > 0;) {
    const auto& text = tokens[i].m_Text;
    if (text == ">" || text == ">>") {
      depth += text == ">" ? 1 : 2;
    } else if (text == "<") {
      if (depth == 0) {
        return false;
      }
      --depth;
    } else if (depth == 0 && text == ":") {
      colon = i;
      found = true;
      break;
    } else if (depth == 0 && (text == "," || text == "(" || text == ")" ||
                              text == "{" || text == "}" || text == ";" ||
                              text == "[" || text == "]" || text == "=")) {
      return false;
    }
  }
  if (!found || colon < 2 || tokens[colon - 1].m_Kind != Token::Kind::Word) {
    return false;
  }
  depth = 0;
  for (size_t i = colon - 1; i-- > 0;) {
    const auto& text = tokens[i].m_Text;
    if (text == ">" || text == ")" || text == "]" || text == "}") {
      ++depth;
    } else if (text == ">>") {
      depth += 2;
    } else if (text == "<" || text == "(" || text == "[" || text == "{") {
      if (depth == 0) {
        return text == "<";
      }
      --depth;
    } else if (depth == 0 && text == ";") {
      return false;
    }
  }
  return false;
}
const BuiltinDoc* BuiltinDoc(std::string_view name) {
  for (const auto& doc : kBuiltinDocs) {
    if (doc.name == name) {
      return &doc;
    }
  }
  return nullptr;
}
}  // namespace
std::optional<std::pair<Span, std::string>> Server::BuiltinSite(
    Analysis& analysis, size_t offset) {
  const auto& tokens = analysis.layout.m_Tokens;
  const auto at = std::partition_point(
      tokens.begin(), tokens.end(),
      [&](const Token& token) { return token.m_Span.m_End <= offset; });
  if (at == tokens.end() || at->m_Span.m_Start > offset) {
    return std::nullopt;
  }
  const auto previous = [&](const auto& from) -> const Token* {
    return from == tokens.begin() ? nullptr : &*(from - 1);
  };
  const auto manual = [&](std::string_view chapter) {
    const auto directory = ManualUri(analysis.source->m_Path);
    return directory.empty()
               ? std::string()
               : "\n\nManual: [" +
                     std::string(chapter.substr(0, chapter.find('#'))) + "](" +
                     directory + std::string(chapter) + ")";
  };
  const auto answer = [&](const std::string& code, std::string_view doc,
                          std::string_view chapter) {
    return std::make_pair(at->m_Span, "```agni\n" + code + "\n```\n\n" +
                                        std::string(doc) + manual(chapter));
  };
  if (at->m_Kind == Token::Kind::Symbol && at->m_Text == "*") {
    // `T*` / `const T*` in a type slot: the star right after a type the checker
    // resolved (or after another such star, `T**`). A dereference `*p` follows
    // no type path.
    size_t stars = 1;
    auto before = at;
    while (before != tokens.begin() && (before - 1)->m_Kind == Token::Kind::Symbol &&
           (before - 1)->m_Text == "*" &&
           (before - 1)->m_Span.m_End == before->m_Span.m_Start) {
      --before, ++stars;
    }
    const auto* type = previous(before);
    if (!type) {
      return std::nullopt;
    }
    const auto path = std::find_if(
        analysis.layout.m_TypePaths.begin(), analysis.layout.m_TypePaths.end(),
        [&](const Span& span) { return span.m_End == type->m_Span.m_End; });
    if (path == analysis.layout.m_TypePaths.end() ||
        path->m_End > analysis.source->m_Text.size()) {
      return std::nullopt;
    }
    const auto* qualifier = previous(std::partition_point(
        tokens.begin(), tokens.end(),
        [&](const Token& token) { return token.m_Span.m_Start < path->m_Start; }));
    const bool read_only = qualifier && qualifier->m_Kind == Token::Kind::Word &&
                           qualifier->m_Text == "const";
    const auto pointee =
        analysis.source->m_Text.substr(path->m_Start, path->m_End - path->m_Start) +
        std::string(stars - 1, '*');
    // `T*?`: the `?` right after this star makes the pointer optional (may be
    // `none`).
    const auto after = at + 1;
    const bool optional = after != tokens.end() &&
                          after->m_Kind == Token::Kind::Symbol && after->m_Text == "?" &&
                          after->m_Span.m_Start == at->m_Span.m_End;
    const auto code =
        (read_only ? "const " : "") + pointee + "*" + (optional ? "?" : "");
    return answer(
        code,
        std::string(optional ? "Optional raw pointer to `"
                             : "Raw pointer to `") +
            (read_only ? "const " : "") + pointee +
            (optional
                 ? "`: 8 bytes, align 8; null is `none`, unwrap it before use. "
                   "Reading or writing through it needs `unsafe`"
                 : "`: 8 bytes, align 8; never null (`T*?` may be). Reading or "
                   "writing through it needs `unsafe`") +
            (read_only ? "; the pointee is read-only." : "."),
        kUnsafeChapter);
  }
  if (at->m_Kind == Token::Kind::Text && at->m_Text.starts_with('$')) {
    // A builtin type inside a `$"` hole (`{x as i32}`): the layout token is the
    // whole literal, so descend through the holes (nested `$"` too) to the hole
    // word.
    Source scan;
    scan.m_Text = analysis.source->m_Text;
    size_t start = at->m_Span.m_Start;
    for (;;) {
      std::vector<InterpolationHole> holes;
      if (!TryInterpolationHoles(scan, start, holes)) {
        return std::nullopt;
      }
      const auto hole = std::find_if(
          holes.begin(), holes.end(),
          [&](const auto& h) { return h.m_Open < offset && offset < h.m_Close; });
      if (hole == holes.end()) {
        return std::nullopt;
      }
      std::vector<Token> inner;
      if (!TryLexInterpolationHole(scan, hole->m_Open + 1, hole->m_Split, inner)) {
        return std::nullopt;
      }
      const auto part =
          std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
            return t.m_Kind != Token::Kind::End && t.m_Span.m_Start <= offset &&
                   offset < t.m_Span.m_End;
          });
      if (part == inner.end()) {
        return std::nullopt;
      }
      if (part->m_Kind == Token::Kind::Text &&
          scan.m_Text.compare(part->m_Span.m_Start, 1, "$") == 0) {
        start = part->m_Span.m_Start;
        continue;
      }
      const auto* doc =
          part->m_Kind == Token::Kind::Word ? BuiltinDoc(part->m_Text) : nullptr;
      if (!doc || doc->name == "raw" || doc->name == "Plain") {
        return std::nullopt;
      }
      return std::make_pair(
          part->m_Span, "```agni\n" + std::string(doc->code) + "\n```\n\n" +
                          std::string(doc->doc) + manual(doc->chapter));
    }
  }
  if (at->m_Kind != Token::Kind::Word) {
    return std::nullopt;
  }
  // Resolve the user's alias or full path and follow any facade re-export.
  // The byte-operation help belongs to the same declaration as dispatch.
  if (const auto* colons = previous(at);
      colons && colons->m_Text == "::" && colons != &tokens.front() &&
      analysis.program && !analysis.program->m_Units.empty()) {
    const auto* module = colons - 1;
    if (module->m_Kind == Token::Kind::Word) {
      while (module - &tokens.front() >= 2 && (module - 1)->m_Text == "::" &&
             (module - 2)->m_Kind == Token::Kind::Word) {
        module -= 2;
      }
      std::string prefix;
      for (auto* segment = module; segment < colons; segment += 2) {
        if (!prefix.empty()) {
          prefix.push_back('.');
        }
        prefix += segment->m_Text;
      }
      const auto& program = *analysis.program;
      const auto& root = *program.m_Units.front();
      if (const auto* owner = ExactUnit(program, root, prefix)) {
        std::string name = at->m_Text;
        if (const auto found = owner->m_ImportedSymbols.find(name);
            found != owner->m_ImportedSymbols.end() &&
            found->second.m_Reexported) {
          name = found->second.m_Name;
          owner = program.m_Units.at(found->second.m_Unit).get();
        }
        if (const auto* op = ByteOperationDoc(name);
            op && program.BuiltinFamily(owner->m_Module, name) ==
                      BuiltinFamily::Memory) {
          return answer(std::string(op->code), op->doc, op->chapter);
        }
      }
    }
  }
  // c-unsafe-ed (H2.5, D687): the builtin `StringView.from_utf8_unchecked` (any
  // alias of StringView before the `.`; a user method of that name resolves
  // first, never here). The receiver mirrors the checker's retype_primitive
  // (c-debt-batch1): one bare word that is an import alias of
  // `std.string.StringView` (the root unit's builtin_types), or the bare
  // `StringView` inside the shipped std. As a `.from_utf8_unchecked` receiver,
  // a `::` path
  // (`std::string::StringView.from_utf8_unchecked`) is E0110 in the checker, so
  // it gets no contract hover; nor does a member receiver
  // (`x.StringView.from_utf8_unchecked(..)`, c-debt-batch2). In a type slot the
  // full path is legal (full_path below).
  const auto names_string_view = [&](const Token* receiver) {
    if (receiver->m_Kind != Token::Kind::Word ||
        (receiver != &tokens.front() &&
         ((receiver - 1)->m_Text == "::" || (receiver - 1)->m_Text == "."))) {
      return false;
    }
    const Unit* root = analysis.program && !analysis.program->m_Units.empty()
                           ? analysis.program->m_Units.front().get()
                           : nullptr;
    if (root) {
      if (const auto found = root->m_BuiltinTypes.find(receiver->m_Text);
          found != root->m_BuiltinTypes.end()) {
        return found->second == Agni::LangItem::StringView &&
               analysis.program->LangStruct(found->second);
      }
      const auto* view =
          analysis.program->LangStruct(Agni::LangItem::StringView);
      return root->m_ShippedStd && view && receiver->m_Text == view->m_Name;
    }
    const auto bound = analysis.import_aliases.find(receiver->m_Text);
    return bound != analysis.import_aliases.end() &&
           bound->second == Type::k_StringViewPath;
  };
  // StringView slice 3 (sv-std3): the type name itself hovers from the std
  // leaf's source (resolution: the lang item struct), so no builtin text
  // answers it here.
  if (const auto* dot = previous(at);
      at->m_Text == "from_utf8_unchecked" && dot && dot->m_Text == "." &&
      dot != &tokens.front() && names_string_view(dot - 1)) {
    return answer(
        "unsafe fn StringView.from_utf8_unchecked(bytes: Slice<u8>): "
        "StringView",
        "Views `bytes` as text without checking it. Contract: `bytes` is "
        "well-formed UTF-8. Needs `unsafe { }` (E0830); binding or returning "
        "the "
        "result is E0902 until views carry loans. `utf8::view` checks instead.",
        "14-unsafe-raw-memory.md#views-from-raw-parts");
  }
  if (at->m_Text == "unsafe") {
    // c-unsafe-ed: the block vs the fn form; a block says whether its `//
    // SAFETY:` comment (manual ch. 14 convention) sits on the comment lines
    // right above it.
    const auto next = at + 1;
    if (next != tokens.end() && next->m_Kind == Token::Kind::Word &&
        next->m_Text == "fn") {
      return answer("unsafe fn",
                    "Declares a contract the compiler cannot check: every call "
                    "sits inside "
                    "an `unsafe { }` block (else E0830), where the caller "
                    "vouches for it. "
                    "State the contract in the doc comment.",
                    kUnsafeChapter);
    }
    if (next != tokens.end() && next->m_Text == "{") {
      const auto& text = analysis.source->m_Text;
      size_t line =
          text.rfind('\n', at->m_Span.m_Start == 0 ? 0 : at->m_Span.m_Start - 1);
      line = line == std::string::npos ? 0 : line + 1;
      // D-C109: the comments above the line holding the block, also when the
      // block is an expression (`let v = unsafe {`); a `/* .. */` comment
      // ending the line above counts. c-debt-batch5: comments come from the
      // lexer-order scan (text_scan.hpp), so a `/*` inside a block comment, a
      // line comment or a text (`see src/*.c */`) opens nothing. c-debt-batch5
      // nit: only the text before the block's line is scanned (bounded work per
      // hover); a truncated scan has not seen the comments above -> no SAFETY
      // claim. c-fmt-newline nit: the scan runs up to the block itself, so a
      // block comment closing on the block's own line (`/* SAFETY: ..\n */
      // unsafe {`) is seen closed and judged like a comment on the line above
      // (it must start its first line).
      const auto scan = ScanText(text.substr(0, at->m_Span.m_Start));
      bool safety = false;
      if (!scan.truncated && !scan.tokens.empty()) {
        const auto& comment = scan.tokens.back();
        if (comment.kind == ScanToken::kBlockComment && comment.closed &&
            comment.span.m_End > line &&
            text.find_first_not_of(" \t", comment.span.m_End) == at->m_Span.m_Start) {
          size_t from = comment.span.m_Start == 0
                            ? 0
                            : text.rfind('\n', comment.span.m_Start - 1);
          from = from == std::string::npos ? 0 : from + 1;
          if (text.find_first_not_of(" \t", from) == comment.span.m_Start) {
            safety = text.substr(comment.span.m_Start,
                                 comment.span.m_End - comment.span.m_Start)
                         .find("SAFETY:") != std::string::npos;
            line = from;
          } else {
            line = 0;  // code before the comment: no comment lines above count
          }
        }
      }
      while (!scan.truncated && !safety && line > 0) {
        // The last byte before the '\n' ending the line above, past trailing
        // blanks.
        auto last = line - 1;
        while (last > 0 && (text[last - 1] == ' ' || text[last - 1] == '\t' ||
                            text[last - 1] == '\r')) {
          --last;
        }
        const auto after = std::partition_point(
            scan.tokens.begin(), scan.tokens.end(),
            [&](const ScanToken& token) { return token.span.m_Start < last; });
        if (last == 0 || after == scan.tokens.begin()) {
          break;
        }
        const auto& comment = *(after - 1);
        if (comment.kind == ScanToken::kString || !comment.closed ||
            comment.span.m_End < last || comment.span.m_End > line - 1) {
          break;  // the line above ends in code, a text or a blank line
        }
        size_t from = comment.span.m_Start == 0
                          ? 0
                          : text.rfind('\n', comment.span.m_Start - 1);
        from = from == std::string::npos ? 0 : from + 1;
        if (text.find_first_not_of(" \t", from) != comment.span.m_Start) {
          break;  // code before the comment on its first line
        }
        // D-C103: doc comments (`///`, `//!`) never count as the SAFETY
        // comment; `////` is a plain comment (docs.cpp rule), so it still can
        // be one.
        const auto first = comment.span.m_Start;
        const bool doc_line =
            comment.kind == ScanToken::kLineComment &&
            first + 2 < comment.span.m_End &&
            (text[first + 2] == '!' ||
             (text[first + 2] == '/' &&
              (first + 3 >= comment.span.m_End || text[first + 3] != '/')));
        if (doc_line) {
          break;
        }
        safety = text.substr(first, comment.span.m_End - first).find("SAFETY:") !=
                 std::string::npos;
        line = from;
      }
      return answer(
          "unsafe { }",
          std::string(
              "Block: the caller vouches for the contracts of the unsafe "
              "operations inside (unsafe calls, `*p`, pointer methods, "
              "`transmute`, `assume_init`, raw views); otherwise an "
              "ordinary block. ") +
              (scan.truncated ? ""
               : safety       ? "Its `// SAFETY:` comment says why they hold."
                              : "No `// SAFETY:` comment above it: by "
                                "convention one says why the contracts hold."),
          kUnsafeChapter);
    }
  }
  const auto* doc = BuiltinDoc(at->m_Text);
  if (!doc) {
    return std::nullopt;
  }
  if (doc->name == "Plain") {
    // A bound slot only: `<T: Plain>`, `<T: Copy + Plain>`: walk back over the
    // `+` list to the `:` after a type parameter whose enclosing bracket is `<`
    // (a field / parameter `x: Plain` sits in `{` / `(`). A user item named
    // `Plain` resolves first.
    if (!PlainBoundSlot(tokens, static_cast<size_t>(at - tokens.begin()))) {
      return std::nullopt;
    }
  }
  if (doc->name == "raw") {
    // Contextual (D595): `&raw` followed by an operand (`&raw x`, `&raw mut x`,
    // `&raw *p`);
    // `&raw as T` / `&raw else` / `&raw;` / `&raw.f` / `&raw(x)` borrow a name
    // `raw`.
    const auto* amp = previous(at);
    const auto next = at + 1;
    if (!amp || amp->m_Text != "&" || next == tokens.end() ||
        next->m_Kind == Token::Kind::End ||
        (next->m_Kind == Token::Kind::Symbol && next->m_Text != "*") ||
        (next->m_Kind == Token::Kind::Word &&
         (next->m_Text == "as" || next->m_Text == "else"))) {
      return std::nullopt;
    }
  }
  return answer(std::string(doc->code), doc->doc, doc->chapter);
}
}  // namespace Agni::lsp
