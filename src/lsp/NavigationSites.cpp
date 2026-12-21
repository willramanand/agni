#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Server.hpp"
#include "lsp/Systems.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Literals.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
namespace
{

// The checker folds a constant `$"..."` in place to one text literal (D607)
// keeping the literal's span; nullptr when it did not (runtime hole: E0901) or
// the literal sits inside an outer interpolation that folded first (its
// operands are gone). Iterative: bodies nest deeply.
auto FoldedText(const Module& module, Span span) -> const Expr*
{
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.m_Functions)
    {
        if (function.m_Body)
        {
            stmts.push_back(function.m_Body.Get());
        }
    }
    for (const auto& constant : module.m_Constants)
    {
        if (constant.m_Expr)
        {
            exprs.push_back(constant.m_Expr.Get());
        }
    }
    for (const auto& global : module.m_Globals)
    {
        if (global.m_Initializer)
        {
            exprs.push_back(global.m_Initializer.Get());
        }
    }
    while (!exprs.empty() || !stmts.empty())
    {
        if (!stmts.empty())
        {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->m_Expr, &stmt->m_Condition, &stmt->m_Place})
            {
                if (*e)
                {
                    exprs.push_back(e->Get());
                }
            }
            for (const auto& child : stmt->m_Statements)
            {
                if (child)
                {
                    stmts.push_back(child.Get());
                }
            }
            for (const auto* s : {&stmt->m_Body, &stmt->m_Otherwise, &stmt->m_Init, &stmt->m_Increment})
            {
                if (*s)
                {
                    stmts.push_back(s->Get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        // The text segments and joins of one literal all carry its span: the
        // outermost node (seen first) decides; an unfolded join means a runtime
        // hole.
        if (e->m_Span.m_Start == span.m_Start && e->m_Span.m_End == span.m_End)
        {
            if (e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Text)
            {
                return e;
            }
            if (e->m_Kind == Expr::Kind::Binary && e->m_Interpolation)
            {
                return nullptr;
            }
        }
        for (const auto& arg : e->m_Args)
        {
            if (arg)
            {
                exprs.push_back(arg.Get());
            }
        }
        for (const auto& arm : e->m_Arms)
        {
            if (arm && arm->m_Guard)
            {
                exprs.push_back(arm->m_Guard.Get());
            }
            if (arm && arm->m_Expr)
            {
                exprs.push_back(arm->m_Expr.Get());
            }
            if (arm && arm->m_Body)
            {
                stmts.push_back(arm->m_Body.Get());
            }
        }
    }
    return nullptr;
}

// Every checked expression of `module` (bodies, constants, globals, module
// static_asserts), outer before inner. Iterative: bodies nest deeply.
void EachExpr(const Module& module, const std::function<void(const Expr&)>& visit)
{
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.m_Functions)
    {
        if (function.m_Body)
        {
            stmts.push_back(function.m_Body.Get());
        }
    }
    for (const auto& constant : module.m_Constants)
    {
        if (constant.m_Expr)
        {
            exprs.push_back(constant.m_Expr.Get());
        }
    }
    for (const auto& global : module.m_Globals)
    {
        if (global.m_Initializer)
        {
            exprs.push_back(global.m_Initializer.Get());
        }
    }
    for (const auto& assertion : module.m_StaticAsserts)
    {
        if (assertion.m_Expr)
        {
            exprs.push_back(assertion.m_Expr.Get());
        }
    }
    while (!exprs.empty() || !stmts.empty())
    {
        if (!stmts.empty())
        {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->m_Expr, &stmt->m_Condition, &stmt->m_Place})
            {
                if (*e)
                {
                    exprs.push_back(e->Get());
                }
            }
            for (const auto& child : stmt->m_Statements)
            {
                if (child)
                {
                    stmts.push_back(child.Get());
                }
            }
            for (const auto* s : {&stmt->m_Body, &stmt->m_Otherwise, &stmt->m_Init, &stmt->m_Increment})
            {
                if (*s)
                {
                    stmts.push_back(s->Get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        visit(*e);
        for (const auto& arg : e->m_Args)
        {
            if (arg)
            {
                exprs.push_back(arg.Get());
            }
        }
        for (const auto& arm : e->m_Arms)
        {
            if (arm && arm->m_Guard)
            {
                exprs.push_back(arm->m_Guard.Get());
            }
            if (arm && arm->m_Expr)
            {
                exprs.push_back(arm->m_Expr.Get());
            }
            if (arm && arm->m_Body)
            {
                stmts.push_back(arm->m_Body.Get());
            }
        }
    }
}

// A folded value as one short quoted line: escapes for quotes / backslashes /
// controls, cut on a UTF-8 boundary past 77 bytes.
auto QuotedValue(const std::string& value) -> std::string
{
    std::string out = "\"";
    size_t i = 0;
    for (; i < value.size() && out.size() < 78; ++i)
    {
        const auto k_C = static_cast<unsigned char>(value[i]);
        if (k_C == '"' || k_C == '\\')
        {
            out += '\\';
            out += static_cast<char>(k_C);
        }
        else if (k_C == '\n')
        {
            out += "\\n";
        }
        else if (k_C == '\r')
        {
            out += "\\r";
        }
        else if (k_C == '\t')
        {
            out += "\\t";
        }
        else if (k_C < 0x20 || k_C == 0x7f)
        {
            char hex[16];
            std::snprintf(hex, sizeof hex, "\\u{%X}", static_cast<unsigned>(k_C));
            out += hex;
        }
        else
        {
            out += static_cast<char>(k_C);
        }
    }
    while (i < value.size() && (static_cast<unsigned char>(value[i]) & 0xc0u) == 0x80u)
    {
        out += value[i++]; // finish the scalar the cut stopped inside
    }
    return out + (i < value.size() ? "...\"" : "\"");
}

} // namespace

// D262: `new T`: the cursor on the `new` keyword answers with what the
// allocation owns.
auto Server::NewSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>
{
    // Parser tokens, not a text scan: `new` inside a comment or string is no
    // allocation.
    const auto& tokens = analysis.m_Layout.m_Tokens;
    // The token holding the offset; a token ending exactly there (`take(` before
    // `new`) is only the neighbour, so it counts when no token starts at or after
    // the offset.
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& token)
                                   {
                                       return token.m_Span.m_End <= offset;
                                   });
    if ((at == tokens.end() || at->m_Span.m_Start > offset) && at != tokens.begin())
    {
        --at;
    }
    if (at == tokens.end() || at->m_Kind != Token::Kind::Word || at->m_Text != "new" || at->m_Span.m_Start > offset ||
        at->m_Span.m_End < offset)
    {
        return std::nullopt;
    }
    const auto k_Start = at->m_Span.m_Start;
    const auto k_End = at->m_Span.m_End;
    // The checker records no link for the type of a `new`: resolve the spelled
    // path from the root.
    std::string name;
    std::string spelled; // spelled: as written (`mod::T`, c-debt-batch10)
    // Words joined by `::`: step over each `::` to the next word.
    for (++at; at != tokens.end() && at->m_Kind == Token::Kind::Word; at += 2)
    {
        name += at->m_Text;
        spelled += at->m_Text;
        if (at + 1 == tokens.end() || at[1].m_Text != "::")
        {
            break;
        }
        name += '.';
        spelled += "::";
    }
    if (name.empty() || !analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto k_Found = ResolveTypeReference(*analysis.m_Program, 0, name);
    if (!k_Found)
    {
        return std::nullopt;
    }
    auto note = NewAllocation(analysis, *k_Found, spelled);
    if (note.empty())
    {
        return std::nullopt;
    }
    return std::make_pair(Span{k_Start, k_End}, std::move(note));
}

// R2 literals (no symbol, so no checker link): a char / byte literal answers
// with its type and scalar (`U+0041`), a text literal with `StringView` and its
// decoded byte length. The token is decoded by the lexer's own helpers on a
// scratch Source, so escapes read exactly as compiled; a malformed literal
// (E0008 / E0007) has no hover beyond its diagnostic.
auto Server::LiteralSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>
{
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_Found = std::partition_point(tokens.begin(), tokens.end(),
                                              [&](const Token& token)
                                              {
                                                  return token.m_Span.m_End <= offset;
                                              });
    if (k_Found == tokens.end() || k_Found->m_Span.m_Start > offset ||
        (k_Found->m_Kind != Token::Kind::Char && k_Found->m_Kind != Token::Kind::Text))
    {
        return std::nullopt;
    }
    // Inside a `$"` hole (c-lsp-interp): the literal under the cursor in the hole
    // expression, nested `$"` read by span (its token keeps only the opener,
    // r2-7-end); hole code that is no literal and no symbol has no hover. The
    // braces belong to the outer literal.
    Token chosen = *k_Found;
    if (chosen.m_Kind == Token::Kind::Text && chosen.m_Text.starts_with('$'))
    {
        Source scan;
        scan.m_Text = analysis.m_Source->m_Text;
        for (;;)
        {
            std::vector<InterpolationHole> holes;
            if (!TryInterpolationHoles(scan, chosen.m_Span.m_Start, holes))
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
                break;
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
            if (k_Part == inner.end() || (k_Part->m_Kind != Token::Kind::Text && k_Part->m_Kind != Token::Kind::Char))
            {
                return std::nullopt;
            }
            chosen = Token{scan.m_Text.substr(k_Part->m_Span.m_Start, k_Part->m_Span.m_End - k_Part->m_Span.m_Start),
                           k_Part->m_Span, k_Part->m_Kind};
            if (!chosen.m_Text.starts_with('$'))
            {
                break;
            }
        }
    }
    const Token* at = &chosen;
    Source scratch;
    scratch.m_Text = at->m_Text;
    std::string code;
    std::string note;
    if (at->m_Kind == Token::Kind::Char)
    {
        size_t cursor = 0;
        uint32_t scalar = 0;
        if (!TryScanCharLiteral(scratch, cursor, scalar))
        {
            return std::nullopt;
        }
        char hex[16];
        if (at->m_Text.front() == 'b')
        {
            std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned>(scalar));
            code = at->m_Text + ": u8";
            note = "Byte value " + std::to_string(scalar) + " (" + hex + ").";
        }
        else
        {
            std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(scalar));
            code = at->m_Text + ": char";
            note = std::string("Unicode scalar ") + hex + " (" + std::to_string(scalar) + ").";
        }
    }
    else
    {
        // `$"` / `$"""` interpolated text: decode_text does not read holes, so no
        // byte count; constant holes fold to one static literal (D607), runtime
        // ones are E0901.
        const bool k_Interpolated = at->m_Text.front() == '$';
        // R6a.9g: `b"..."` byte strings hover as `Slice<u8>` with their byte
        // count.
        const bool k_ByteString = at->m_Text.starts_with("b\"");
        const size_t k_Prefix = k_Interpolated || k_ByteString ? 1 : 0;
        const Token k_Whole{at->m_Text, {0, at->m_Text.size()}, Token::Kind::Text};
        std::string bytes;
        if (!k_Interpolated)
        {
            const bool k_Decoded =
                k_ByteString ? TryDecodeByteText(scratch, k_Whole, bytes) : TryDecodeText(scratch, k_Whole, bytes);
            if (!k_Decoded)
            {
                return std::nullopt;
            }
        }
        // Long literals are cut (on a UTF-8 boundary, never inside an escape such
        // as
        // `\u{1F600}`) so the hover stays one short line.
        // Raw `"""` text (D561) has no escapes: a `\` there is one plain byte
        // (c-debt-batch2).
        const bool k_Raw = at->m_Text.compare(k_Prefix, 3, "\"\"\"") == 0;
        size_t cut = at->m_Text.size();
        if (cut > 80)
        {
            cut = 77;
            while (cut > 0 && (static_cast<unsigned char>(at->m_Text[cut]) & 0xc0u) == 0x80u)
            {
                --cut;
            }
            for (size_t i = 0; i < cut && !k_Raw; ++i)
            {
                if (at->m_Text[i] != '\\')
                {
                    continue;
                }
                size_t end = i + 2; // `\n`, `\\`, `\"` ...
                if (i + 1 < at->m_Text.size() && at->m_Text[i + 1] == 'x')
                {
                    end = i + 4; // `\xNN`
                }
                if (i + 1 < at->m_Text.size() && at->m_Text[i + 1] == 'u')
                {
                    const auto k_Close = at->m_Text.find('}', i);
                    end = k_Close == std::string::npos ? at->m_Text.size() : k_Close + 1;
                }
                if (end > cut)
                {
                    cut = i;
                    break;
                }
                i = end - 1;
            }
        }
        // Raw `"""` text (D561): its opening run + first line, so a multi-line
        // literal stays one short line too.
        if (k_Raw)
        {
            const auto k_Run =
                std::min(at->m_Text.find_first_not_of('"', k_Prefix) - k_Prefix, (at->m_Text.size() - k_Prefix) / 2);
            const auto k_Newline = at->m_Text.find('\n');
            cut = std::min({cut, k_Newline == std::string::npos ? at->m_Text.size() : k_Newline});
            while (cut > 0 && (at->m_Text[cut - 1] == '\r' || at->m_Text[cut - 1] == ' '))
            {
                --cut;
            }
            code = cut < at->m_Text.size() ? at->m_Text.substr(0, cut) + "..." + std::string(k_Run, '"') : at->m_Text;
        }
        else
        {
            code = cut < at->m_Text.size() ? at->m_Text.substr(0, cut) + "...\"" : at->m_Text;
        }
        code += k_ByteString ? ": Slice<u8>" : ": StringView";
        const Expr* folded = k_Interpolated && analysis.m_Program && !analysis.m_Program->m_Units.empty()
                                 ? FoldedText(analysis.m_Program->m_Units[0]->m_Module, at->m_Span)
                                 : nullptr;
        if (folded)
        {
            // In a code block: the value may hold backticks (a fence closes only at
            // a line start, and the quoted line starts with `"`).
            note = std::string("Interpolated text") + (k_Raw ? " (raw)" : "") + ", folded: byte_len " +
                   std::to_string(folded->m_Text.size()) + " (UTF-8, static).\n\n```agni\n" +
                   QuotedValue(folded->m_Text) + "\n```";
        }
        else if (k_Interpolated)
        {
            note = std::string("Interpolated text") + (k_Raw ? " (raw)" : "") +
                   ": constant holes fold to one static literal; runtime holes "
                   "need a handler "
                   "target such as "
                   "`buf.try_write`.";
        }
        else if (k_ByteString)
        {
            note = "len " + std::to_string(bytes.size()) + " (bytes, static).";
        }
        else
        {
            note =
                "byte_len " + std::to_string(bytes.size()) + (k_Raw ? " (UTF-8, static, raw)." : " (UTF-8, static).");
        }
    }
    return std::make_pair(at->m_Span, "```agni\n" + code + "\n```\n\n" + note);
}

// c-static-assert-ed3: `memory::size_of<T>()` / `align_of<T>()` /
// `offset_of<T>(.f)` hover the usize the checker folded for the current target
// (one layout walker, D666); `static_assert` hovers that its condition held (a
// failing one shows its E0835 diagnostic instead).
auto Server::LayoutSite(Analysis& analysis, size_t offset) -> std::optional<std::pair<Span, std::string>>
{
    if (!analysis.m_Program || analysis.m_Program->m_Units.empty())
    {
        return std::nullopt;
    }
    const auto& tokens = analysis.m_Layout.m_Tokens;
    const auto k_At = std::partition_point(tokens.begin(), tokens.end(),
                                           [&](const Token& token)
                                           {
                                               return token.m_Span.m_End <= offset;
                                           });
    if (k_At == tokens.end() || k_At->m_Span.m_Start > offset || k_At->m_Kind != Token::Kind::Word)
    {
        return std::nullopt;
    }
    const auto& word = k_At->m_Text;
    const bool k_Assertion = word == "static_assert";
    if (!k_Assertion && word != "size_of" && word != "align_of" && word != "offset_of")
    {
        return std::nullopt;
    }
    const Expr* best = nullptr;
    EachExpr(analysis.m_Program->m_Units[0]->m_Module,
             [&](const Expr& e)
             {
                 if (e.m_Span.m_Start > k_At->m_Span.m_Start || e.m_Span.m_End < k_At->m_Span.m_End ||
                     (best && best->m_Span.m_End - best->m_Span.m_Start <= e.m_Span.m_End - e.m_Span.m_Start))
                 {
                     return;
                 }
                 // The checker tags each folded query (layout_query): offset_of becomes an
                 // Integer (args gone); size_of / align_of stay a PointerMethod (a generic
                 // `T` is answered per instance, no constant); a held assertion = `true`.
                 const bool k_Match =
                     k_Assertion ? e.m_Kind == Expr::Kind::Boolean && e.m_Span.m_Start == k_At->m_Span.m_Start
                     : word == "offset_of"
                         ? e.m_LayoutQuery && e.m_Kind == Expr::Kind::Integer
                         : e.m_LayoutQuery && e.m_Kind == Expr::Kind::PointerMethod && e.m_Text == word;
                 if (k_Match)
                 {
                     best = &e;
                 }
             });
    if (!best)
    {
        return std::nullopt;
    }
    const auto& text = analysis.m_Source->m_Text;
    auto code = text.substr(best->m_Span.m_Start, best->m_Span.m_End - best->m_Span.m_Start);
    if (const auto k_Newline = code.find('\n'); k_Newline != std::string::npos || code.size() > 80)
    {
        size_t cut = std::min<size_t>(k_Newline, 77);
        // Never inside a UTF-8 scalar (an identifier or message with multi-byte
        // characters).
        while (cut > 0 && cut < code.size() && (static_cast<unsigned char>(code[cut]) & 0xc0u) == 0x80u)
        {
            --cut;
        }
        code = code.substr(0, cut) + "...";
    }
    std::string note;
    if (k_Assertion)
    {
        note = "Static assertion: the condition holds for target '" + analysis.m_Target +
               "' (checked at compile time, no code).";
    }
    else if (best->m_Constant)
    {
        note = "`usize` constant **" + std::to_string(static_cast<uint64_t>(*best->m_Constant)) + "** for target '" +
               analysis.m_Target + "' (" +
               (word == "size_of"    ? "alloc size"
                : word == "align_of" ? "ABI alignment"
                                     : "byte offset of the field path") +
               ").";
    }
    else
    {
        note = "`usize`: answered per instance (the type is a generic parameter; each "
               "instance is laid out when lowered).";
    }
    return std::make_pair(best->m_Span, "```agni\n" + code + "\n```\n\n" + note);
}

} // namespace Agni::Lsp
