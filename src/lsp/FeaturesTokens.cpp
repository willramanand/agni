// textDocument/semanticTokens/{full,full/delta,range}
// (history.md#editor-tooling-r3 R3c.5, D220, D251): resolved identifiers only,
// from the checker's references of this document plus the type paths it
// resolved. Keywords, literals and comments stay with tree-sitter / TextMate.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/Resolution.hpp"
#include "analysis/ResolutionIndex.hpp"
#include "lsp/Documents.hpp"
#include "lsp/NavigationConformance.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "protocol/Json.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/PathSpans.hpp"
#include "syntax/Token.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
namespace
{
// Legend order is the wire encoding: the index into these arrays.
enum class TokenType : uint32_t
{
    Namespace,
    TypeName,
    Struct,
    Enum,
    EnumMember,
    FunctionName,
    MethodName,
    Property,
    Variable,
    TypeParameter, // R4c c1 generic parameter names (D559), declarations only
    String,        // raw `"""` text (D561), one token per line
};
constexpr std::array<std::string_view, 11> k_TokenTypes = {"namespace",  "type",          "struct", "enum",
                                                           "enumMember", "function",      "method", "property",
                                                           "variable",   "typeParameter", "string"};
enum class TokenModifier : uint32_t
{
    Declaration = 1u << 0u,
    Readonly = 1u << 1u,
    DefaultLibrary = 1u << 2u, // builtin types (D369); std declarations once std ships
    Mutable = 1u << 3u,
    Public = 1u << 4u,
};
constexpr std::array<std::string_view, 5> k_TokenModifiers = {"declaration", "readonly", "defaultLibrary", "mutable",
                                                              "public"};
auto TypeOf(SymbolReference::Kind kind) -> uint32_t
{
    switch (kind)
    {
    case SymbolReference::Kind::Local:
        return static_cast<uint32_t>(TokenType::Variable);
    case SymbolReference::Kind::Function:
        return static_cast<uint32_t>(TokenType::FunctionName);
    case SymbolReference::Kind::Method:
        return static_cast<uint32_t>(TokenType::MethodName);
    case SymbolReference::Kind::Structure:
        return static_cast<uint32_t>(TokenType::Struct);
    case SymbolReference::Kind::Field:
        return static_cast<uint32_t>(TokenType::Property);
    case SymbolReference::Kind::Enumeration:
        return static_cast<uint32_t>(TokenType::Enum);
    case SymbolReference::Kind::Variant:
        return static_cast<uint32_t>(TokenType::EnumMember);
    case SymbolReference::Kind::Constant:
        return static_cast<uint32_t>(TokenType::Variable);
    case SymbolReference::Kind::Module:
        return static_cast<uint32_t>(TokenType::Namespace);
    case SymbolReference::Kind::Alias:
        return static_cast<uint32_t>(TokenType::TypeName);
    }
    return static_cast<uint32_t>(TokenType::Variable);
}
auto ModifiersOf(const SymbolReference& reference) -> uint32_t
{
    uint32_t bits = 0;
    if (reference.m_File == reference.m_Target && reference.m_Span.m_Start == reference.m_Declaration.m_Start &&
        reference.m_Span.m_End == reference.m_Declaration.m_End)
    {
        bits |= static_cast<uint32_t>(TokenModifier::Declaration);
    }
    if (reference.m_Kind == SymbolReference::Kind::Constant)
    {
        bits |= static_cast<uint32_t>(TokenModifier::Readonly);
    }
    if (reference.m_Kind == SymbolReference::Kind::Local && reference.m_Detail.starts_with("var "))
    {
        bits |= static_cast<uint32_t>(TokenModifier::Mutable);
    }
    if (reference.m_Kind != SymbolReference::Kind::Local && reference.m_PublicSymbol)
    {
        bits |= static_cast<uint32_t>(TokenModifier::Public);
    }
    return bits;
}
struct Token
{
    size_t m_Start = 0, m_End = 0;
    uint32_t m_Type = 0, m_Modifiers = 0;
};
} // namespace

auto Server::SemanticTokensLegend() -> Json
{
    auto types = Json::Array();
    for (const auto k_Name : k_TokenTypes)
    {
        types.Push(Json::String(std::string(k_Name)));
    }
    auto modifiers = Json::Array();
    for (const auto k_Name : k_TokenModifiers)
    {
        modifiers.Push(Json::String(std::string(k_Name)));
    }
    return Json::Object().Set("tokenTypes", std::move(types)).Set("tokenModifiers", std::move(modifiers));
}
// The encoded token stream of the document's analysis over [from, to) bytes, at
// most semantic_token_cap tokens (max_semantic_tokens; more -> cut, counted,
// announced).
auto Server::SemanticData(Document& document, size_t from, size_t to) -> std::optional<std::vector<uint32_t>>
{
    auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const auto& text = analysis->m_Source->m_Text;
    std::vector<Token> tokens;
    std::vector<std::pair<size_t, size_t>> synthSelfDeclSpans;
    if (analysis->m_Program && !analysis->m_Program->m_Units.empty())
    {
        for (const auto& fn : analysis->m_Program->m_Units[0]->m_Module.m_Functions)
        {
            if (HasSynthesizedSelfParam(fn))
            {
                const auto& span = fn.m_Parameters.front().m_Span;
                if (span.m_Start <= span.m_End && span.m_End <= text.size() &&
                    text.compare(span.m_Start, span.m_End - span.m_Start, "self") != 0)
                {
                    synthSelfDeclSpans.emplace_back(span.m_Start, span.m_End);
                }
            }
        }
    }
    for (const auto& reference : analysis->m_Index.m_References)
    {
        if (reference.m_File != analysis->m_Source->m_Path || reference.m_Span.m_End <= reference.m_Span.m_Start ||
            reference.m_Span.m_End > text.size())
        {
            continue;
        }
        // Skip bogus decl tokens emitted on `fn` for Beta2026 synthesized implicit `self`.
        if (reference.m_Kind == SymbolReference::Kind::Local &&
            (reference.m_Detail.starts_with("let self: ") || reference.m_Detail.starts_with("var self: ")) &&
            std::find(synthSelfDeclSpans.begin(), synthSelfDeclSpans.end(),
                      std::pair{reference.m_Span.m_Start, reference.m_Span.m_End}) != synthSelfDeclSpans.end())
        {
            continue;
        }
        tokens.push_back(
            {reference.m_Span.m_Start, reference.m_Span.m_End, TypeOf(reference.m_Kind), ModifiersOf(reference)});
        // D369: the receiver type of a method declaration (`fn Point.sum` /
        // `fn Pair::make`) before the name.
        const bool k_Declaration = (ModifiersOf(reference) & static_cast<uint32_t>(TokenModifier::Declaration)) != 0;
        size_t sepLen = 0;
        if (reference.m_Kind == SymbolReference::Kind::Method && k_Declaration && analysis->m_Program)
        {
            if (reference.m_Span.m_Start > 1 && text[reference.m_Span.m_Start - 1] == '.')
            {
                sepLen = 1;
            }
            else if (reference.m_Span.m_Start > 2 && text[reference.m_Span.m_Start - 1] == ':' &&
                     text[reference.m_Span.m_Start - 2] == ':')
            {
                sepLen = 2;
            }
        }
        if (sepLen != 0)
        {
            auto start = reference.m_Span.m_Start - sepLen;
            while (start > 0 && (std::isalnum(static_cast<unsigned char>(text[start - 1])) || text[start - 1] == '_'))
            {
                --start;
            }
            const auto k_Type = text.substr(start, reference.m_Span.m_Start - sepLen - start);
            if (analysis->m_Program.has_value() && !k_Type.empty())
            {
                if (const auto k_Found = ResolveTypeReference(*analysis->m_Program, 0, k_Type))
                {
                    tokens.push_back(
                        {start, reference.m_Span.m_Start - sepLen, TypeOf(k_Found->m_Kind),
                         ModifiersOf(*k_Found) & ~uint32_t{static_cast<uint32_t>(TokenModifier::Declaration)}});
                }
            }
        }
    }
    // D369: an import's module prefixes (`shapes::` in `import shapes::geometry
    // as geo;`); the last segment and the alias come from the references above.
    for (const auto& [k_Module, k_Span] : analysis->m_Imports)
    {
        (void)k_Module;
        if (k_Span.m_End > text.size() || k_Span.m_End <= k_Span.m_Start)
        {
            continue;
        }
        // The span starts at the first `@target(...)` annotation when there is one.
        // Parser tokens, not a text scan (c-debt-batch2): comments are no tokens,
        // so a comment holding `import` (or sitting between path segments) misleads
        // nothing. The keyword is the first word `import` in the span; each word
        // followed by `::` is a module prefix.
        const auto& lexed = analysis->m_Layout.m_Tokens;
        auto at = std::partition_point(lexed.begin(), lexed.end(),
                                       [&](const Agni::Token& t)
                                       {
                                           return t.m_Span.m_Start < k_Span.m_Start;
                                       });
        while (at != lexed.end() && at->m_Span.m_Start < k_Span.m_End &&
               (at->m_Kind != Agni::Token::Kind::Word || at->m_Text != "import"))
        {
            ++at;
        }
        if (at == lexed.end() || at->m_Span.m_Start >= k_Span.m_End)
        {
            continue;
        }
        for (++at; at != lexed.end() && at + 1 != lexed.end() && at->m_Span.m_End <= k_Span.m_End &&
                   at->m_Kind == Agni::Token::Kind::Word && (at + 1)->m_Text == "::";
             at += 2)
        {
            tokens.push_back({at->m_Span.m_Start, at->m_Span.m_End, static_cast<uint32_t>(TokenType::Namespace), 0});
        }
    }
    // Type paths the checker resolved (signatures, annotations): module segments
    // + the type.
    if (analysis->m_Program && !analysis->m_Program->m_Units.empty())
    {
        const auto& unit = *analysis->m_Program->m_Units[0];
        for (const auto& typePath : analysis->m_Layout.m_TypePaths)
        {
            const auto k_Segments = PathSpans(text, typePath.m_Start, typePath.m_End);
            std::string name;
            for (size_t i = 0; i < k_Segments.size(); ++i)
            {
                name +=
                    (i ? "." : "") + text.substr(k_Segments[i].m_Start, k_Segments[i].m_End - k_Segments[i].m_Start);
                std::optional<SymbolReference> found;
                if (k_Segments.size() == 1 && IsBuiltinTypeName(name))
                {
                    // D369: a builtin type (i32, bool, ...) is the default library's
                    // type.
                    tokens.push_back({k_Segments[i].m_Start, k_Segments[i].m_End,
                                      static_cast<uint32_t>(TokenType::TypeName),
                                      static_cast<uint32_t>(TokenModifier::DefaultLibrary)});
                    continue;
                }
                if (i + 1 == k_Segments.size())
                {
                    found = ResolveTypeReference(*analysis->m_Program, 0, name);
                }
                else if (unit.m_Imports.contains(name))
                {
                    found.emplace();
                    found->m_Kind = SymbolReference::Kind::Module;
                }
                if (found)
                {
                    tokens.push_back(
                        {k_Segments[i].m_Start, k_Segments[i].m_End, TypeOf(found->m_Kind),
                         found->m_Kind == SymbolReference::Kind::Module
                             ? 0
                             : ModifiersOf(*found) & ~uint32_t{static_cast<uint32_t>(TokenModifier::Declaration)}});
                }
            }
        }
    }
    // Generic parameter names (D559): parsed only, so no checker references;
    // `const N` reads as a readonly type parameter.
    if (analysis->m_Program && !analysis->m_Program->m_Units.empty())
    {
        const auto& lexed = analysis->m_Layout.m_Tokens;
        for (const auto& fn : analysis->m_Program->m_Units[0]->m_Module.m_Functions)
        {
            if (!HasSynthesizedSelfParam(fn) || !fn.m_Body)
            {
                continue;
            }
            const auto k_Mods =
                fn.m_Parameters.front().m_MutableBinding ? static_cast<uint32_t>(TokenModifier::Mutable) : 0u;
            auto at = std::partition_point(lexed.begin(), lexed.end(),
                                           [&](const Agni::Token& t)
                                           {
                                               return t.m_Span.m_Start < fn.m_Body->m_Span.m_Start;
                                           });
            for (; at != lexed.end() && at->m_Span.m_End <= fn.m_Body->m_Span.m_End; ++at)
            {
                if (at->m_Kind == Agni::Token::Kind::Word && at->m_Text == "self" && at->m_Span.m_End <= text.size() &&
                    (at == lexed.begin() || (at[-1].m_Text != "." && at[-1].m_Text != "::")))
                {
                    tokens.push_back(
                        {at->m_Span.m_Start, at->m_Span.m_End, static_cast<uint32_t>(TokenType::Variable), k_Mods});
                }
            }
        }
        for (const auto& site : GenericSites(analysis->m_Program->m_Units[0]->m_Module, analysis->m_Layout.m_Tokens))
        {
            const auto& span = site.m_Param->m_Span;
            if (span.m_End <= span.m_Start || span.m_End > text.size())
            {
                continue;
            }
            tokens.push_back({span.m_Start, span.m_End, static_cast<uint32_t>(TokenType::TypeParameter),
                              static_cast<uint32_t>(TokenModifier::Declaration) |
                                  (site.m_Param->m_ConstType ? static_cast<uint32_t>(TokenModifier::Readonly) : 0u)});
            for (const auto& use : GenericUses(analysis->m_Layout.m_Tokens, site))
            {
                if (use.m_End <= text.size())
                {
                    tokens.push_back({use.m_Start, use.m_End, static_cast<uint32_t>(TokenType::TypeParameter),
                                      site.m_Param->m_ConstType ? static_cast<uint32_t>(TokenModifier::Readonly) : 0u});
                }
            }
        }
    }
    // Raw `"""` text (D561) may span lines: one string token per line piece (no
    // client is assumed to support multiline tokens). Other literals stay with
    // the grammars.
    const auto k_StringLines = [&](size_t from, size_t until)
    {
        for (auto start = from; start < until;)
        {
            auto end = text.find('\n', start);
            end = end == std::string::npos || end > until ? until : end;
            auto pieceEnd = end;
            if (pieceEnd > start && text[pieceEnd - 1] == '\r')
            {
                --pieceEnd;
            }
            if (pieceEnd > start)
            {
                tokens.push_back({start, pieceEnd, static_cast<uint32_t>(TokenType::String), 0});
            }
            start = end + 1;
        }
    };
    // `$"` / `$"""` (c-lsp-interp): the literal parts are string tokens (`{{` /
    // `}}` stay text), hole expressions are left to the checker's references like
    // normal code; text literals inside a hole are strings and nested `$"`
    // literals split the same way (a work list, not recursion: nesting is bounded
    // only by the parser's stack-derived limit).
    std::unique_ptr<Source> scratch;
    std::vector<Span> literals;
    for (const auto& token : analysis->m_Layout.m_Tokens)
    {
        if (token.m_Kind != Agni::Token::Kind::Text || token.m_Span.m_End > text.size())
        {
            continue;
        }
        if (!token.m_Text.starts_with('$'))
        {
            if (token.m_Text.starts_with("\"\"\""))
            {
                k_StringLines(token.m_Span.m_Start, token.m_Span.m_End); // raw text (D561)
            }
            continue;
        }
        if (!scratch)
        {
            scratch = std::make_unique<Source>();
            scratch->m_Text = text; // scans report into a Source: never the analysis' own
        }
        literals.push_back(token.m_Span);
        while (!literals.empty())
        {
            const auto k_Literal = literals.back();
            literals.pop_back();
            std::vector<InterpolationHole> holes;
            if (!TryInterpolationHoles(*scratch, k_Literal.m_Start, holes))
            {
                scratch->m_Diagnostics.clear();
                k_StringLines(k_Literal.m_Start, k_Literal.m_End);
                continue;
            }
            auto holeFrom = k_Literal.m_Start;
            for (const auto& hole : holes)
            {
                k_StringLines(holeFrom, hole.m_Open);
                std::vector<Agni::Token> inner;
                if (!TryLexInterpolationHole(*scratch, hole.m_Open + 1, hole.m_Split, inner))
                {
                    inner.clear();
                    scratch->m_Diagnostics.clear();
                }
                for (const auto& part : inner)
                {
                    if (part.m_Kind != Agni::Token::Kind::Text || part.m_Span.m_End > hole.m_Split)
                    {
                        continue;
                    }
                    if (part.m_Text.starts_with('$'))
                    {
                        literals.push_back(part.m_Span);
                    }
                    else
                    {
                        k_StringLines(part.m_Span.m_Start, part.m_Span.m_End);
                    }
                }
                holeFrom = hole.m_Close + 1;
            }
            k_StringLines(holeFrom, k_Literal.m_End);
        }
    }
    // Sorted, one token per identifier: the first recorded wins at a start,
    // overlaps dropped.
    std::stable_sort(tokens.begin(), tokens.end(),
                     [](const Token& a, const Token& b)
                     {
                         return a.m_Start < b.m_Start;
                     });
    const LineIndex k_Lines(text);
    std::vector<uint32_t> data;
    size_t previousEnd = 0;
    size_t kept = 0;
    int64_t line = 0;
    int64_t character = 0;
    bool truncated = false;
    for (const auto& token : tokens)
    {
        if ((kept && token.m_Start < previousEnd) || token.m_End <= from || token.m_Start >= to)
        {
            continue;
        }
        if (kept == m_SemanticTokenCap)
        {
            truncated = true;
            break;
        }
        const auto k_Start = k_Lines.Position(token.m_Start, m_Utf8);
        const auto k_End = k_Lines.Position(token.m_End, m_Utf8);
        const auto k_StartLine = k_Start.IntegerAt("line");
        const auto k_StartCharacter = k_Start.IntegerAt("character");
        const auto k_EndLine = k_End.IntegerAt("line");
        const auto k_EndCharacter = k_End.IntegerAt("character");
        if (!k_StartLine || !k_StartCharacter || !k_EndLine || !k_EndCharacter || *k_EndLine != *k_StartLine)
        {
            continue; // identifiers never span lines; defensive
        }
        const auto k_AtLine = *k_StartLine;
        const auto k_AtCharacter = *k_StartCharacter;
        const auto k_Length = *k_EndCharacter - k_AtCharacter;
        data.push_back(static_cast<uint32_t>(k_AtLine - line));
        data.push_back(static_cast<uint32_t>(k_AtLine == line ? k_AtCharacter - character : k_AtCharacter));
        data.push_back(static_cast<uint32_t>(k_Length));
        data.push_back(token.m_Type);
        data.push_back(token.m_Modifiers);
        line = k_AtLine;
        character = k_AtCharacter;
        previousEnd = token.m_End;
        ++kept;
    }
    // D368: every cut counts, but the notice shows once per document version
    // (full, delta and range requests come per keystroke / scroll).
    if (truncated)
    {
        ++m_Stats.m_TruncatedResponses;
        if (std::exchange(document.m_TokensCutNoted, document.m_Version) != document.m_Version)
        {
            ShowMessage(2, "Agni semantic tokens cut at " + std::to_string(m_SemanticTokenCap) + " tokens for " +
                               document.m_Uri);
        }
    }
    return data;
}
namespace
{
auto Encoded(const std::vector<uint32_t>& data, size_t from = 0, size_t to = SIZE_MAX) -> Json
{
    auto result = Json::Array();
    for (size_t i = from; i < std::min(to, data.size()); ++i)
    {
        result.Push(Json::Number(static_cast<int64_t>(data[i])));
    }
    return result;
}
} // namespace
auto Server::SemanticTokensFull(Document& document) -> Json
{
    auto data = SemanticData(document, 0, SIZE_MAX);
    if (!data)
    {
        return {};
    }
    // One resultId per document (D251): the latest full / delta answer replaces
    // the last.
    document.m_TokensId = std::to_string(++m_TokenResults);
    document.m_Tokens = std::move(*data);
    return Json::Object().Set("resultId", Json::String(document.m_TokensId)).Set("data", Encoded(document.m_Tokens));
}
auto Server::SemanticTokensDelta(Document& document, const Json& params) -> Json
{
    const auto* previous = params.StringAt("previousResultId");
    // Client ids are only compared, never trusted (history.md#editor-tooling-r3
    // "Security"): an unknown or older id answers the full stream.
    if (!previous || document.m_TokensId.empty() || *previous != document.m_TokensId)
    {
        return SemanticTokensFull(document);
    }
    auto data = SemanticData(document, 0, SIZE_MAX);
    if (!data)
    {
        return {};
    }
    const auto& old = document.m_Tokens;
    size_t prefix = 0;
    while (prefix < old.size() && prefix < data->size() && old[prefix] == (*data)[prefix])
    {
        ++prefix;
    }
    size_t suffix = 0;
    while (suffix < old.size() - prefix && suffix < data->size() - prefix &&
           old[old.size() - 1 - suffix] == (*data)[data->size() - 1 - suffix])
    {
        ++suffix;
    }
    auto edits = Json::Array();
    if (prefix != old.size() || prefix != data->size())
    {
        edits.Push(Json::Object()
                       .Set("start", Json::Number(static_cast<int64_t>(prefix)))
                       .Set("deleteCount", Json::Number(static_cast<int64_t>(old.size() - prefix - suffix)))
                       .Set("data", Encoded(*data, prefix, data->size() - suffix)));
    }
    document.m_TokensId = std::to_string(++m_TokenResults);
    document.m_Tokens = std::move(*data);
    return Json::Object().Set("resultId", Json::String(document.m_TokensId)).Set("edits", std::move(edits));
}
auto Server::SemanticTokensRange(Document& document, const Json& params) -> Json
{
    const auto* analysis = Current(document);
    if (!analysis)
    {
        return {};
    }
    const LineIndex k_Lines(analysis->m_Source->m_Text);
    const auto* range = params.Get("range");
    const auto k_From = k_Lines.Offset(range->Get("start"), m_Utf8);
    const auto k_To = k_Lines.Offset(range->Get("end"), m_Utf8);
    if (!k_From || !k_To || *k_To < *k_From)
    {
        return Json::Object().Set("data", Json::Array());
    }
    auto data = SemanticData(document, *k_From, *k_To);
    if (!data)
    {
        return {};
    }
    return Json::Object().Set("data", Encoded(*data));
}
} // namespace Agni::Lsp
