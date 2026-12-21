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

namespace Agni::Lsp
{
namespace
{
struct BuiltinDoc
{
    std::string_view m_Name, m_Code, m_Doc, m_Chapter;
};
constexpr std::string_view k_Scalars = "03-types.md#scalar-types";
constexpr std::string_view k_UnsafeChapter = "14-unsafe-raw-memory.md#unsafe-blocks-and-functions";
constexpr std::array<BuiltinDoc, 23> k_BuiltinDocs = {{
    {"i8", "i8", "Signed 8-bit integer: 1 byte, align 1; -128 to 127.", k_Scalars},
    {"i16", "i16", "Signed 16-bit integer: 2 bytes, align 2; -32768 to 32767.", k_Scalars},
    {"i32", "i32", "Signed 32-bit integer: 4 bytes, align 4; -2147483648 to 2147483647.", k_Scalars},
    {"i64", "i64",
     "Signed 64-bit integer: 8 bytes, align 8; -9223372036854775808 to "
     "9223372036854775807.",
     k_Scalars},
    {"i128", "i128", "Signed 128-bit integer: 16 bytes, align 16; -2^127 to 2^127 - 1.", k_Scalars},
    {"u8", "u8", "Unsigned 8-bit integer: 1 byte, align 1; 0 to 255.", k_Scalars},
    {"u16", "u16", "Unsigned 16-bit integer: 2 bytes, align 2; 0 to 65535.", k_Scalars},
    {"u32", "u32", "Unsigned 32-bit integer: 4 bytes, align 4; 0 to 4294967295.", k_Scalars},
    {"u64", "u64", "Unsigned 64-bit integer: 8 bytes, align 8; 0 to 18446744073709551615.", k_Scalars},
    {"u128", "u128", "Unsigned 128-bit integer: 16 bytes, align 16; 0 to 2^128 - 1.", k_Scalars},
    {"isize", "isize",
     "Signed pointer-width integer: 8 bytes, align 8 (64-bit on every target "
     "today); range of "
     "`i64`.",
     k_Scalars},
    {"usize", "usize",
     "Unsigned pointer-width integer: 8 bytes, align 8 (64-bit on every target "
     "today); range of "
     "`u64`. Sizes, lengths and indexes.",
     k_Scalars},
    {"f32", "f32", "IEEE 754 binary32 float: 4 bytes, align 4; about 7 decimal digits.", "03-types.md#floating-point"},
    {"f64", "f64", "IEEE 754 binary64 float: 8 bytes, align 8; about 15-17 decimal digits.",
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
    {"bool", "bool", "`true` / `false`: 1 byte, align 1; not an integer.", "03-types.md#bool-and-comparisons"},
    {"char", "char",
     "One Unicode scalar value: 4 bytes, align 4; U+0000 to U+D7FF and U+E000 "
     "to U+10FFFF.",
     "03-types.md#char"},
    {"void", "void", "No result: size 0; only as a return type.", k_Scalars},
    {"never", "never",
     "The result type of a function that does not return: no value, a call "
     "ends the path.",
     "01-tour.md#control-flow"},
    {"unsafe", "unsafe",
     "Keyword: an `unsafe { }` block vouches for its raw-pointer operations; "
     "an `unsafe fn` is "
     "called only inside one.",
     k_UnsafeChapter},
    {"raw", "&raw place / &raw mut place",
     "Keyword after `&`: the place's address as a raw pointer (`const T*` / "
     "`T*`); making it is "
     "safe, using it needs `unsafe`.",
     k_UnsafeChapter},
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
constexpr std::string_view k_PlainChapter = "14-unsafe-raw-memory.md#plain-types-and-byte-operations";
// H2.3b (spec section 15 Raw memory rules 3 / 4 / 7): `std::memory` byte
// operations.
constexpr std::array<BuiltinDoc, 7> k_ByteOperationDocs = {{
    {"bitcast", "memory::bitcast<U>(v: T): U",
     "Rereads `v`'s bytes as `U`. Safe: both types Plain (E0832) and the same "
     "size (E0831).",
     k_PlainChapter},
    {"transmute", "memory::transmute<U>(v: T): U",
     "Rereads `v`'s bytes as `U` for any equal-sized types (E0831); needs "
     "`unsafe { }` (E0830): "
     "the bytes must be a valid `U`. Prefer `bitcast` for Plain types.",
     k_PlainChapter},
    {"bytes_of", "memory::bytes_of(v: &T): Slice<u8>", "Views a Plain `v` (E0832) as its bytes; the view borrows `v`.",
     k_PlainChapter},
    {"bytes_of_mut", "memory::bytes_of_mut(v: &mut T): SliceMut<u8>",
     "Views a Plain `v` (E0832) as mutable bytes; the view borrows `v` "
     "mutably.",
     k_PlainChapter},
    {"zeroed", "memory::zeroed<T>(): T", "An all-zero `T`; `T` must be Plain (E0832).", k_PlainChapter},
    {"c_zeroed", "memory::c_zeroed<T>(): T",
     "An all-zero `T` for C out-structs: padding, nullable pointers and c "
     "enums are fine; "
     "non-null pointers, references and native enums are not (E0832).",
     k_PlainChapter},
    {"read_from", "memory::read_from<T>(bytes: Slice<u8>, offset: usize): T",
     "Copies a Plain `T` (E0832) out of `bytes` at any `offset` (unaligned is "
     "fine); "
     "bounds-checked, past the end panics P0006.",
     k_PlainChapter},
}};
auto ByteOperationDoc(std::string_view name) -> const BuiltinDoc*
{
    for (const auto& doc : k_ByteOperationDocs)
    {
        if (doc.m_Name == name)
        {
            return &doc;
        }
    }
    return nullptr;
}
// `Plain` at `index` sits in a generic bound slot: `<T: A + Plain>` / `<U, T:
// Plain>` (the bound list back to a `:` after a parameter name whose enclosing
// bracket is `<`).
auto PlainBoundSlot(const std::vector<Token>& tokens, size_t index) -> bool
{
    int depth = 0;
    size_t colon = 0;
    bool found = false;
    for (size_t i = index; i-- > 0;)
    {
        const auto& text = tokens[i].m_Text;
        if (text == ">" || text == ">>")
        {
            depth += text == ">" ? 1 : 2;
        }
        else if (text == "<")
        {
            if (depth == 0)
            {
                return false;
            }
            --depth;
        }
        else if (depth == 0 && text == ":")
        {
            colon = i;
            found = true;
            break;
        }
        else if (depth == 0 && (text == "," || text == "(" || text == ")" || text == "{" || text == "}" ||
                                text == ";" || text == "[" || text == "]" || text == "="))
        {
            return false;
        }
    }
    if (!found || colon < 2 || tokens[colon - 1].m_Kind != Token::Kind::Word)
    {
        return false;
    }
    depth = 0;
    for (size_t i = colon - 1; i-- > 0;)
    {
        const auto& text = tokens[i].m_Text;
        if (text == ">" || text == ")" || text == "]" || text == "}")
        {
            ++depth;
        }
        else if (text == ">>")
        {
            depth += 2;
        }
        else if (text == "<" || text == "(" || text == "[" || text == "{")
        {
            if (depth == 0)
            {
                return text == "<";
            }
            --depth;
        }
        else if (depth == 0 && text == ";")
        {
            return false;
        }
    }
    return false;
}
auto BuiltinDoc(std::string_view name) -> const BuiltinDoc*
{
    for (const auto& doc : k_BuiltinDocs)
    {
        if (doc.m_Name == name)
        {
            return &doc;
        }
    }
    return nullptr;
}
} // namespace
auto Server::BuiltinSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>
{
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                           [&](const Token& token)
                                           {
                                               return token.m_Span.m_End <= offset;
                                           });
    if (k_At == tokens.end() || k_At->m_Span.m_Start > offset)
    {
        return std::nullopt;
    }
    const auto k_Previous = [&](const auto& from) -> const Token*
    {
        return from == tokens.begin() ? nullptr : &*(from - 1);
    };
    const auto k_Manual = [&](std::string_view chapter)
    {
        const auto k_Directory = ManualUri(analysis.m_Source->m_Path);
        return k_Directory.empty() ? std::string()
                                   : "\n\nManual: [" + std::string(chapter.substr(0, chapter.find('#'))) + "](" +
                                         k_Directory + std::string(chapter) + ")";
    };
    const auto k_Answer = [&](const std::string& code, std::string_view doc, std::string_view chapter)
    {
        return std::make_pair(k_At->m_Span, "```agni\n" + code + "\n```\n\n" + std::string(doc) + k_Manual(chapter));
    };
    if (k_At->m_Kind == Token::Kind::Symbol && k_At->m_Text == "*")
    {
        // `T*` / `const T*` in a type slot: the star right after a type the checker
        // resolved (or after another such star, `T**`). A dereference `*p` follows
        // no type path.
        size_t stars = 1;
        auto before = k_At;
        while (before != tokens.begin() && (before - 1)->m_Kind == Token::Kind::Symbol && (before - 1)->m_Text == "*" &&
               (before - 1)->m_Span.m_End == before->m_Span.m_Start)
        {
            --before, ++stars;
        }
        const auto* type = k_Previous(before);
        if (!type)
        {
            return std::nullopt;
        }
        const auto k_Path = std::find_if(analysis.m_Layout.m_TypePaths.begin(), analysis.m_Layout.m_TypePaths.end(),
                                         [&](const Span& span)
                                         {
                                             return span.m_End == type->m_Span.m_End;
                                         });
        if (k_Path == analysis.m_Layout.m_TypePaths.end() || k_Path->m_End > analysis.m_Source->m_Text.size())
        {
            return std::nullopt;
        }
        const auto* qualifier = k_Previous(std::partition_point(tokens.begin(), tokens.end(),
                                                                [&](const Token& token)
                                                                {
                                                                    return token.m_Span.m_Start < k_Path->m_Start;
                                                                }));
        const bool k_ReadOnly = qualifier && qualifier->m_Kind == Token::Kind::Word && qualifier->m_Text == "const";
        const auto k_Pointee = analysis.m_Source->m_Text.substr(k_Path->m_Start, k_Path->m_End - k_Path->m_Start) +
                               std::string(stars - 1, '*');
        // `T*?`: the `?` right after this star makes the pointer optional (may be
        // `none`).
        const auto k_After = k_At + 1;
        const bool k_Optional = k_After != tokens.end() && k_After->m_Kind == Token::Kind::Symbol &&
                                k_After->m_Text == "?" && k_After->m_Span.m_Start == k_At->m_Span.m_End;
        const auto k_Code = (k_ReadOnly ? "const " : "") + k_Pointee + "*" + (k_Optional ? "?" : "");
        return k_Answer(k_Code,
                        std::string(k_Optional ? "Optional raw pointer to `" : "Raw pointer to `") +
                            (k_ReadOnly ? "const " : "") + k_Pointee +
                            (k_Optional ? "`: 8 bytes, align 8; null is `none`, unwrap it before use. "
                                          "Reading or writing through it needs `unsafe`"
                                        : "`: 8 bytes, align 8; never null (`T*?` may be). Reading or "
                                          "writing through it needs `unsafe`") +
                            (k_ReadOnly ? "; the pointee is read-only." : "."),
                        k_UnsafeChapter);
    }
    if (k_At->m_Kind == Token::Kind::Text && k_At->m_Text.starts_with('$'))
    {
        // A builtin type inside a `$"` hole (`{x as i32}`): the layout token is the
        // whole literal, so descend through the holes (nested `$"` too) to the hole
        // word.
        Source scan;
        scan.m_Text = analysis.m_Source->m_Text;
        size_t start = k_At->m_Span.m_Start;
        for (;;)
        {
            std::vector<InterpolationHole> holes;
            if (!TryInterpolationHoles(scan, start, holes))
            {
                return std::nullopt;
            }
            const auto k_Hole = std::find_if(holes.begin(), holes.end(),
                                             [&](const auto& h)
                                             {
                                                 return h.m_Open < offset && offset < h.m_Close;
                                             });
            if (k_Hole == holes.end())
            {
                return std::nullopt;
            }
            std::vector<Token> inner;
            if (!TryLexInterpolationHole(scan, k_Hole->m_Open + 1, k_Hole->m_Split, inner))
            {
                return std::nullopt;
            }
            const auto k_Part = std::find_if(inner.begin(), inner.end(),
                                             [&](const Token& t)
                                             {
                                                 return t.m_Kind != Token::Kind::End && t.m_Span.m_Start <= offset &&
                                                        offset < t.m_Span.m_End;
                                             });
            if (k_Part == inner.end())
            {
                return std::nullopt;
            }
            if (k_Part->m_Kind == Token::Kind::Text && scan.m_Text.compare(k_Part->m_Span.m_Start, 1, "$") == 0)
            {
                start = k_Part->m_Span.m_Start;
                continue;
            }
            const auto* doc = k_Part->m_Kind == Token::Kind::Word ? BuiltinDoc(k_Part->m_Text) : nullptr;
            if (!doc || doc->m_Name == "raw" || doc->m_Name == "Plain")
            {
                return std::nullopt;
            }
            return std::make_pair(k_Part->m_Span, "```agni\n" + std::string(doc->m_Code) + "\n```\n\n" +
                                                      std::string(doc->m_Doc) + k_Manual(doc->m_Chapter));
        }
    }
    if (k_At->m_Kind != Token::Kind::Word)
    {
        return std::nullopt;
    }
    // Resolve the user's alias or full path and follow any facade re-export.
    // The byte-operation help belongs to the same declaration as dispatch.
    if (const auto* colons = k_Previous(k_At); colons && colons->m_Text == "::" && colons != &tokens.front() &&
                                               analysis.m_Program && !analysis.m_Program->m_Units.empty())
    {
        const auto* module = colons - 1;
        if (module->m_Kind == Token::Kind::Word)
        {
            while (module - &tokens.front() >= 2 && (module - 1)->m_Text == "::" &&
                   (module - 2)->m_Kind == Token::Kind::Word)
            {
                module -= 2;
            }
            std::string prefix;
            for (auto* segment = module; segment < colons; segment += 2)
            {
                if (!prefix.empty())
                {
                    prefix.push_back('.');
                }
                prefix += segment->m_Text;
            }
            const auto& program = *analysis.m_Program;
            const auto& root = *program.m_Units.front();
            if (const auto* owner = ExactUnit(program, root, prefix))
            {
                std::string name = k_At->m_Text;
                if (const auto k_Found = owner->m_ImportedSymbols.find(name);
                    k_Found != owner->m_ImportedSymbols.end() && k_Found->second.m_Reexported)
                {
                    name = k_Found->second.m_Name;
                    owner = program.m_Units.at(k_Found->second.m_Unit).get();
                }
                if (const auto* op = ByteOperationDoc(name);
                    op && program.BuiltinFamily(owner->m_Module, name) == BuiltinFamily::Memory)
                {
                    return k_Answer(std::string(op->m_Code), op->m_Doc, op->m_Chapter);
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
    const auto k_NamesStringView = [&](const Token* receiver)
    {
        if (receiver->m_Kind != Token::Kind::Word ||
            (receiver != &tokens.front() && ((receiver - 1)->m_Text == "::" || (receiver - 1)->m_Text == ".")))
        {
            return false;
        }
        const Unit* root = analysis.m_Program && !analysis.m_Program->m_Units.empty()
                               ? analysis.m_Program->m_Units.front().get()
                               : nullptr;
        if (root)
        {
            if (const auto k_Found = root->m_BuiltinTypes.find(receiver->m_Text); k_Found != root->m_BuiltinTypes.end())
            {
                return k_Found->second == Agni::LangItem::StringView && analysis.m_Program->LangStruct(k_Found->second);
            }
            const auto* view = analysis.m_Program->LangStruct(Agni::LangItem::StringView);
            return root->m_ShippedStd && view && receiver->m_Text == view->m_Name;
        }
        const auto k_Bound = analysis.m_ImportAliases.find(receiver->m_Text);
        return k_Bound != analysis.m_ImportAliases.end() && k_Bound->second == Type::k_StringViewPath;
    };
    // StringView slice 3 (sv-std3): the type name itself hovers from the std
    // leaf's source (resolution: the lang item struct), so no builtin text
    // answers it here.
    if (const auto* dot = k_Previous(k_At); k_At->m_Text == "from_utf8_unchecked" && dot &&
                                            (dot->m_Text == "." || dot->m_Text == "::") && dot != &tokens.front() &&
                                            k_NamesStringView(dot - 1))
    {
        const bool k_Beta = dot->m_Text == "::" ||
                            (analysis.m_Program && !analysis.m_Program->m_Units.empty() &&
                             analysis.m_Program->m_Units.front()->m_Module.m_LanguageMode == LanguageMode::Beta2026);
        const std::string_view k_Sep = k_Beta ? "::" : ".";
        return k_Answer("unsafe fn StringView" + std::string(k_Sep) +
                            "from_utf8_unchecked(bytes: Slice<u8>): StringView",
                        "Views `bytes` as text without checking it. Contract: `bytes` is "
                        "well-formed UTF-8. Needs `unsafe { }` (E0830); binding or returning "
                        "the "
                        "result is E0902 until views carry loans. `utf8::view` checks instead.",
                        "14-unsafe-raw-memory.md#views-from-raw-parts");
    }
    if (k_At->m_Text == "unsafe")
    {
        // c-unsafe-ed: the block vs the fn form; a block says whether its `//
        // SAFETY:` comment (manual ch. 14 convention) sits on the comment lines
        // right above it.
        const auto k_Next = k_At + 1;
        if (k_Next != tokens.end() && k_Next->m_Kind == Token::Kind::Word && k_Next->m_Text == "fn")
        {
            return k_Answer("unsafe fn",
                            "Declares a contract the compiler cannot check: every call "
                            "sits inside "
                            "an `unsafe { }` block (else E0830), where the caller "
                            "vouches for it. "
                            "State the contract in the doc comment.",
                            k_UnsafeChapter);
        }
        if (k_Next != tokens.end() && k_Next->m_Text == "{")
        {
            const auto& text = analysis.m_Source->m_Text;
            size_t line = text.rfind('\n', k_At->m_Span.m_Start == 0 ? 0 : k_At->m_Span.m_Start - 1);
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
            const auto k_Scan = ScanText(text.substr(0, k_At->m_Span.m_Start));
            bool safety = false;
            if (!k_Scan.m_Truncated && !k_Scan.m_Tokens.empty())
            {
                const auto& comment = k_Scan.m_Tokens.back();
                if (comment.m_Kind == ScanToken::Kind::BlockComment && comment.m_Closed &&
                    comment.m_Span.m_End > line &&
                    text.find_first_not_of(" \t", comment.m_Span.m_End) == k_At->m_Span.m_Start)
                {
                    size_t from = comment.m_Span.m_Start == 0 ? 0 : text.rfind('\n', comment.m_Span.m_Start - 1);
                    from = from == std::string::npos ? 0 : from + 1;
                    if (text.find_first_not_of(" \t", from) == comment.m_Span.m_Start)
                    {
                        safety = text.substr(comment.m_Span.m_Start, comment.m_Span.m_End - comment.m_Span.m_Start)
                                     .find("SAFETY:") != std::string::npos;
                        line = from;
                    }
                    else
                    {
                        line = 0; // code before the comment: no comment lines above count
                    }
                }
            }
            while (!k_Scan.m_Truncated && !safety && line > 0)
            {
                // The last byte before the '\n' ending the line above, past trailing
                // blanks.
                auto last = line - 1;
                while (last > 0 && (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\r'))
                {
                    --last;
                }
                const auto k_After = std::partition_point(k_Scan.m_Tokens.begin(), k_Scan.m_Tokens.end(),
                                                          [&](const ScanToken& token)
                                                          {
                                                              return token.m_Span.m_Start < last;
                                                          });
                if (last == 0 || k_After == k_Scan.m_Tokens.begin())
                {
                    break;
                }
                const auto& comment = *(k_After - 1);
                if (comment.m_Kind == ScanToken::Kind::String || !comment.m_Closed || comment.m_Span.m_End < last ||
                    comment.m_Span.m_End > line - 1)
                {
                    break; // the line above ends in code, a text or a blank line
                }
                size_t from = comment.m_Span.m_Start == 0 ? 0 : text.rfind('\n', comment.m_Span.m_Start - 1);
                from = from == std::string::npos ? 0 : from + 1;
                if (text.find_first_not_of(" \t", from) != comment.m_Span.m_Start)
                {
                    break; // code before the comment on its first line
                }
                // D-C103: doc comments (`///`, `//!`) never count as the SAFETY
                // comment; `////` is a plain comment (docs.cpp rule), so it still can
                // be one.
                const auto k_First = comment.m_Span.m_Start;
                const bool k_DocLine =
                    comment.m_Kind == ScanToken::Kind::LineComment && k_First + 2 < comment.m_Span.m_End &&
                    (text[k_First + 2] == '!' ||
                     (text[k_First + 2] == '/' && (k_First + 3 >= comment.m_Span.m_End || text[k_First + 3] != '/')));
                if (k_DocLine)
                {
                    break;
                }
                safety = text.substr(k_First, comment.m_Span.m_End - k_First).find("SAFETY:") != std::string::npos;
                line = from;
            }
            return k_Answer("unsafe { }",
                            std::string("Block: the caller vouches for the contracts of the unsafe "
                                        "operations inside (unsafe calls, `*p`, pointer methods, "
                                        "`transmute`, `assume_init`, raw views); otherwise an "
                                        "ordinary block. ") +
                                (k_Scan.m_Truncated ? ""
                                 : safety           ? "Its `// SAFETY:` comment says why they hold."
                                                    : "No `// SAFETY:` comment above it: by "
                                                      "convention one says why the contracts hold."),
                            k_UnsafeChapter);
        }
    }
    const auto* doc = BuiltinDoc(k_At->m_Text);
    if (!doc)
    {
        return std::nullopt;
    }
    if (doc->m_Name == "Plain")
    {
        // A bound slot only: `<T: Plain>`, `<T: Copy + Plain>`: walk back over the
        // `+` list to the `:` after a type parameter whose enclosing bracket is `<`
        // (a field / parameter `x: Plain` sits in `{` / `(`). A user item named
        // `Plain` resolves first.
        if (!PlainBoundSlot(tokens, static_cast<size_t>(k_At - tokens.begin())))
        {
            return std::nullopt;
        }
    }
    if (doc->m_Name == "raw")
    {
        // Contextual (D595): `&raw` followed by an operand (`&raw x`, `&raw mut x`,
        // `&raw *p`);
        // `&raw as T` / `&raw else` / `&raw;` / `&raw.f` / `&raw(x)` borrow a name
        // `raw`.
        const auto* amp = k_Previous(k_At);
        const auto k_Next = k_At + 1;
        if (!amp || amp->m_Text != "&" || k_Next == tokens.end() || k_Next->m_Kind == Token::Kind::End ||
            (k_Next->m_Kind == Token::Kind::Symbol && k_Next->m_Text != "*") ||
            (k_Next->m_Kind == Token::Kind::Word && (k_Next->m_Text == "as" || k_Next->m_Text == "else")))
        {
            return std::nullopt;
        }
    }
    return k_Answer(std::string(doc->m_Code), doc->m_Doc, doc->m_Chapter);
}
} // namespace Agni::Lsp
