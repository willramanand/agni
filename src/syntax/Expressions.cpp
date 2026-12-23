#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::Precedence(const std::string& op) -> int
{
    if (op == "??")
    {
        return 1;
    }
    if (op == "||")
    {
        return 2;
    }
    if (op == "&&")
    {
        return 3;
    }
    if (op == "|")
    {
        return 4;
    }
    if (op == "^")
    {
        return 5;
    }
    if (op == "&")
    {
        return 6;
    }
    if (op == "==" || op == "!=")
    {
        return 7;
    }
    if (op == "<" || op == "<=" || op == ">" || op == ">=")
    {
        return 8;
    }
    if (op == "<<" || op == ">>")
    {
        return 9;
    }
    if (op == "+" || op == "-" || op == "+%" || op == "-%")
    {
        return 10;
    }
    if (op == "*" || op == "/" || op == "%" || op == "*%")
    {
        return 11;
    }
    return 0;
}

void Parser::ParseInitializer(Expr& e)
{
    const ShorthandClosureScope k_InitScope(*this, false);
    MarkPrevious(SyntaxLayout::Role::List);
    e.m_Kind = Expr::Kind::Initializer;
    if (!At("}"))
    {
        do
        {
            if (At(".."))
            { // RF1.a (D1026): `{ a: 1, .. }` = the rest take defaults;
              // FR-274: `{ a: 1, ..base }` = copy update from `base`
                const auto k_DotDot = Take();
                if (At("}") || At(","))
                {
                    e.m_RestDefaults = true;
                    break;
                }
                if (e.m_Args.empty())
                {
                    Fail("E0003", "copy update '..base' requires at least one explicit field override",
                         k_DotDot.m_Span);
                    return;
                }
                e.m_UpdateBase = ParseExpression();
                if (m_Stopped || !e.m_UpdateBase)
                {
                    return;
                }
                e.m_UpdateBaseSpan = {k_DotDot.m_Span.m_Start, e.m_UpdateBase->m_Span.m_End};
                if (Eat(",") && !At("}"))
                {
                    Fail("E0003", "copy update '..base' must be the final entry in a struct initializer",
                         Peek().m_Span);
                    return;
                }
                break;
            }
            const auto k_Field = ParseIdentifier();
            if (m_Stopped)
            {
                return;
            }
            e.m_FieldNames.push_back(k_Field.m_Text);
            E val;
            if (m_LanguageMode == LanguageMode::Beta2026 && !At(":") && (At(",") || At("}")))
            {
                val = Synthetic(Expr::Kind::Name, k_Field.m_Text, k_Field.m_Span);
                val->m_FieldShorthand = true;
            }
            else
            {
                Need(":");
                val = ParseExpression();
                if (m_Stopped)
                {
                    return;
                }
            }
            e.m_Args.push_back(std::move(val));
        } while (Eat(",") && !At("}"));
    }
    const auto k_Rbrace = Need("}");
    if (m_Stopped)
    {
        return;
    }
    e.m_Span.m_End = k_Rbrace.m_Span.m_End;
    TreeLimit(e);
    if (!m_Stopped && e.m_UpdateBase)
    {
        e.m_TreeDepth = std::max(e.m_TreeDepth, e.m_UpdateBase->m_TreeDepth + 1);
        if (e.m_TreeDepth > k_Limits.m_Expression)
        {
            Fail("E0002",
                 "expression tree depth exceeds the compiler's stack-derived limit "
                 "of " +
                     std::to_string(k_Limits.m_Expression),
                 e.m_Span);
        }
    }
}

auto Parser::Synthetic(Expr::Kind kind, std::string text, Span span) -> E
{
    auto e = MakeExpr();
    e->m_Kind = kind;
    e->m_Text = std::move(text);
    e->m_Span = span;
    return e;
}

auto Parser::HiddenBinding(std::string_view name, bool mutableBinding, E value, Span span) -> S
{
    auto st = MakeStmt();
    st->m_Kind = Stmt::Kind::Binding;
    st->m_Name = name;
    st->m_MutableBinding = mutableBinding;
    st->m_Expr = std::move(value);
    st->m_Span = span;
    return st;
}

auto Parser::ParseIfExpression(const Token& t) -> E
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return {};
    }
    auto match = MakeExpr();
    match->m_Kind = Expr::Kind::Match;
    match->m_Text = "if";
    match->m_Span.m_Start = t.m_Span.m_Start;
    auto then = MakeMatchArm();
    const size_t k_OuterLocals = m_LocalNames.size();
    if (Eat("let"))
    {
        then->m_Span.m_Start = Peek().m_Span.m_Start;
        match->m_Text = "if let";
        if (LetNameForm())
        {
            // D1120: `if let name = optional { a } else { b }`: the then arm binds
            // the payload as its one binding, with no pattern (checker if_let_name).
            then->m_Bindings.push_back(ParseIdentifier().m_Text);
        }
        else
        {
            ParseMatchPattern(*then);
        }
        Need("=");
        auto scrut = ParseExpression(1, false);
        if (m_Stopped)
        {
            m_LocalNames.resize(k_OuterLocals);
            return {};
        }
        match->m_Args.push_back(std::move(scrut));
        m_LocalNames.insert(m_LocalNames.end(), then->m_Bindings.begin(), then->m_Bindings.end());
    }
    else
    {
        auto cond = ParseExpression(1, false);
        if (m_Stopped)
        {
            return {};
        }
        match->m_Args.push_back(std::move(cond));
        then->m_Span.m_Start = Peek().m_Span.m_Start;
    }
    ParseIfArm(*then);
    m_LocalNames.resize(k_OuterLocals);
    if (m_Stopped)
    {
        return {};
    }
    auto otherwise = MakeMatchArm();
    otherwise->m_Wildcard = true;
    if (!At("else"))
    {
        FailNote("E0003", "an `if` expression needs an `else` arm", Peek().m_Span,
                 "its value is needed whichever way the condition goes: `if c { a "
                 "} else "
                 "{ b }`; a statement `if (c) { .. }` (at the start of a "
                 "statement) needs "
                 "no `else`");
        return {};
    }
    otherwise->m_Span.m_Start = Take().m_Span.m_Start;
    if (At("if"))
    {
        const auto k_Word = Take();
        otherwise->m_Expr = ParseIfExpression(k_Word);
        if (m_Stopped)
        {
            return {};
        }
        TreeLimit(*otherwise->m_Expr);
        if (m_Stopped)
        {
            return {};
        }
        otherwise->m_Span.m_End = otherwise->m_Expr->m_Span.m_End;
    }
    else
    {
        ParseIfArm(*otherwise);
        if (m_Stopped)
        {
            return {};
        }
    }
    match->m_Arms.push_back(std::move(then));
    match->m_Arms.push_back(std::move(otherwise));
    match->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    return match;
}

auto Parser::CollapseBraces(std::string_view text, bool escapes) -> std::string
{
    std::string out;
    for (size_t i = 0; i < text.size(); ++i)
    {
        out += text[i];
        if (escapes && text[i] == '\\' && i + 1 < text.size())
        {
            out += text[++i];
            if (text[i] == 'u' && i + 1 < text.size() && text[i + 1] == '{')
            {
                for (++i; i < text.size() && text[i] != '}'; ++i)
                {
                    out += text[i];
                }
                if (i < text.size())
                {
                    out += text[i];
                }
            }
        }
        else if ((text[i] == '{' || text[i] == '}') && i + 1 < text.size() && text[i + 1] == text[i])
        {
            ++i;
        }
    }
    return out;
}

auto Parser::ParseInterpolated(const Token& t) -> E
{
    std::vector<InterpolationHole> holes;
    if (!m_Scans)
    {
        m_Scans = std::make_shared<InterpolationScans>();
    }
    size_t scanEnd = 0;
    if (!TryScanInterpolated(m_Source, t.m_Span.m_Start, &holes, 0, m_Scans.get(), scanEnd))
    {
        m_Stopped = true;
        return {};
    }
    std::vector<std::string> segments;
    if (t.m_Text.starts_with("$\"\"\""))
    {
        // Each hole reads as one U+0001 byte, so decode_raw sees the line structure
        // (newlines inside a hole are not content lines), the marks map its error
        // offsets back to the source, and the value splits at the holes. Copying
        // only this level's own text keeps nested `$"""` linear (a full copy per
        // level was O(size x depth)).
        std::string masked;
        std::vector<RawHoleMark> marks;
        size_t at = t.m_Span.m_Start + 1;
        for (const auto& hole : holes)
        {
            masked.append(m_Source.m_Text, at, hole.m_Open - at);
            marks.push_back({masked.size(), hole.m_Close + 1 - hole.m_Open});
            masked += '\x01';
            at = hole.m_Close + 1;
        }
        masked.append(m_Source.m_Text, at, t.m_Span.m_End - at);
        if (static_cast<size_t>(std::count(masked.begin(), masked.end(), '\x01')) != holes.size())
        {
            Fail("E0007", "an interpolated raw text literal cannot hold U+0001", t.m_Span);
            return {};
        }
        std::string value;
        if (!TryDecodeRawMasked(m_Source, Token{masked, {t.m_Span.m_Start + 1, t.m_Span.m_End}, Token::Kind::Text},
                                marks, value))
        {
            m_Stopped = true;
            return {};
        }
        size_t from = 0;
        for (size_t i = 0; i <= holes.size(); ++i)
        {
            const size_t k_To = i < holes.size() ? value.find('\x01', from) : value.size();
            segments.push_back(CollapseBraces(std::string_view(value).substr(from, k_To - from), false));
            from = k_To + 1;
        }
    }
    else
    {
        size_t at = t.m_Span.m_Start + 2;
        for (size_t i = 0; i <= holes.size(); ++i)
        {
            const size_t k_To = i < holes.size() ? holes[i].m_Open : t.m_Span.m_End - 1;
            const auto k_Text = CollapseBraces(std::string_view(m_Source.m_Text).substr(at, k_To - at), true);
            // The segment's own span (quotes stand on `$"` / the braces): escape
            // errors point inside it, at the escape when no `{{` / `}}` collapsed.
            std::string decoded;
            if (!TryDecodeText(m_Source, Token{'"' + k_Text + '"', {at - 1, k_To + 1}, Token::Kind::Text}, decoded))
            {
                m_Stopped = true;
                return {};
            }
            segments.push_back(std::move(decoded));
            at = i < holes.size() ? holes[i].m_Close + 1 : at;
        }
    }
    const auto k_Text = [&](std::string value)
    {
        auto e = MakeExpr();
        e->m_Kind = Expr::Kind::Integer;
        e->m_Literal = Expr::Literal::Text;
        m_TextLiterals = true;
        e->m_Text = std::move(value);
        e->m_Span = t.m_Span;
        return e;
    };
    const auto k_Join = [&](E left, E right)
    {
        auto e = MakeExpr();
        e->m_Kind = Expr::Kind::Binary;
        e->m_Text = "+";
        e->m_Interpolation = true;
        e->m_Span = t.m_Span;
        e->m_Args.push_back(std::move(left));
        e->m_Args.push_back(std::move(right));
        TreeLimit(*e);
        return e;
    };
    E result = k_Text(std::move(segments[0]));
    for (size_t i = 0; i < holes.size(); ++i)
    {
        const auto& hole = holes[i];
        std::vector<Token> tokens;
        if (!TryLexRange(m_Source, hole.m_Open + 1, hole.m_Split, nullptr, tokens, m_Scans.get()))
        {
            m_Stopped = true;
            return {};
        }
        if (tokens.size() == 1)
        {
            Fail("E0007", "an interpolation hole needs an expression", {hole.m_Open, hole.m_Close + 1});
            return {};
        }
        Parser inner(m_Source, tokens, nullptr, false, m_LanguageMode);
        inner.m_Depth = m_Depth;
        inner.m_Scans = m_Scans;
        auto value = inner.ParseExpression();
        if (inner.m_Stopped)
        {
            m_Stopped = true;
            return {};
        }
        if (inner.Peek().m_Kind != Token::Kind::End)
        {
            Fail("E0003", "unexpected '" + inner.Peek().m_Text + "' in an interpolation hole", inner.Peek().m_Span);
            return {};
        }
        result = k_Join(std::move(result), std::move(value));
        if (m_Stopped)
        {
            return {};
        }
        if (hole.m_Split != hole.m_Close)
        {
            // R5.9a: the raw `,alignment:format` text and its source range; a handler
            // target reads it (D614), any other use refuses it (D600).
            result->m_LinkName = m_Source.m_Text.substr(hole.m_Split, hole.m_Close - hole.m_Split);
            result->m_FieldIndices = {hole.m_Split, hole.m_Close};
        }
        if (!segments[i + 1].empty())
        {
            result = k_Join(std::move(result), k_Text(std::move(segments[i + 1])));
            if (m_Stopped)
            {
                return {};
            }
        }
    }
    return result;
}

auto Parser::AsyncClosureFollows() const -> bool
{
    if (!At("async"))
    {
        return false;
    }
    if (m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
    {
        return true;
    }
    return m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "gen" &&
           m_Tokens[m_Position + 2].m_Text == "fn";
}

void Parser::FailAsyncGenerator(Span span, const char* message)
{
    FailRule(DiagnosticRules::k_AsyncGenerator, span, message, "async-generator",
             "Use `async fn` or implement `std::iter::Iterator` with `type Item = "
             "...;`.",
             "async gen", {{"syntax", span, "async generator syntax"}});
}

auto Parser::ParseAsyncClosure(const Token& asyncTok, std::string_view inlineHint, size_t spanStart) -> E
{
    if (Eat("gen"))
    {
        Span errSpan = asyncTok.m_Span;
        errSpan.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        FailAsyncGenerator(errSpan, "`async gen fn` closures have been removed");
        return {};
    }
    const auto k_FnKw = Take();
    return ParseClosureLiteral(k_FnKw, /*asyncClosure=*/true,
                               spanStart == SIZE_MAX ? asyncTok.m_Span.m_Start : spanStart, inlineHint);
}

auto Parser::ShorthandClosureKind(const Token& first) const -> ShorthandClosureForm
{
    if (m_LanguageMode != LanguageMode::Beta2026 || m_DisallowShorthandClosure)
    {
        return ShorthandClosureForm::None;
    }
    if (first.m_Kind == Token::Kind::Word)
    {
        if (!ReservedWord(first.m_Text) && ValidIdentifier(first.m_Text) && At("=>"))
        {
            return ShorthandClosureForm::SingleParam;
        }
        return ShorthandClosureForm::None;
    }
    if (first.m_Text != "(" || m_TypeRemainder.has_value())
    {
        return ShorthandClosureForm::None;
    }
    static constexpr size_t k_MaxParams = 64;
    static constexpr size_t k_MaxScanTokens = 256;
    const auto k_ReturnTypeArrowFollows = [&](size_t colonIdx) -> bool
    {
        size_t paren = 0;
        size_t bracket = 0;
        size_t angle = 0;
        const size_t k_End = std::min(m_Tokens.size(), colonIdx + 1 + k_MaxParams);
        for (size_t k = colonIdx + 1; k < k_End; ++k)
        {
            const auto& tok = m_Tokens[k];
            if (tok.m_Kind == Token::Kind::End || tok.m_Text == "{" || tok.m_Text == "}" ||
                (tok.m_Text == ";" && bracket == 0))
            {
                return false;
            }
            if (tok.m_Text == "(")
            {
                ++paren;
            }
            else if (tok.m_Text == ")")
            {
                if (paren == 0)
                {
                    return false;
                }
                --paren;
            }
            else if (tok.m_Text == "[")
            {
                ++bracket;
            }
            else if (tok.m_Text == "]")
            {
                if (bracket == 0)
                {
                    return false;
                }
                --bracket;
            }
            else if (tok.m_Text == "<")
            {
                ++angle;
            }
            else if (angle > 0 && !tok.m_Text.empty() && tok.m_Text.front() == '>')
            {
                size_t closes = 0;
                while (closes < tok.m_Text.size() && tok.m_Text[closes] == '>')
                {
                    ++closes;
                }
                angle -= std::min(angle, closes);
            }
            else if (paren == 0 && bracket == 0 && angle == 0)
            {
                if (tok.m_Text == ",")
                {
                    return false;
                }
                if (tok.m_Text == "=>")
                {
                    return k > colonIdx + 1;
                }
            }
        }
        return false;
    };
    if (m_Position < m_Tokens.size() && m_Tokens[m_Position].m_Text == ")")
    {
        if (m_Position + 1 < m_Tokens.size())
        {
            if (m_Tokens[m_Position + 1].m_Text == "=>")
            {
                return ShorthandClosureForm::Parenthesized;
            }
            if (m_Tokens[m_Position + 1].m_Text == ":" && k_ReturnTypeArrowFollows(m_Position + 1))
            {
                return ShorthandClosureForm::InvalidHeader;
            }
        }
        return ShorthandClosureForm::None;
    }
    size_t i = m_Position;
    size_t params = 0;
    bool valid = true;
    while (i < m_Tokens.size())
    {
        const auto& tok = m_Tokens[i];
        if (tok.m_Kind != Token::Kind::Word || ReservedWord(tok.m_Text) || !ValidIdentifier(tok.m_Text))
        {
            valid = false;
            break;
        }
        ++params;
        if (params > k_MaxParams)
        {
            valid = false;
            break;
        }
        ++i;
        if (i < m_Tokens.size() && m_Tokens[i].m_Text == ",")
        {
            ++i;
            if (i < m_Tokens.size() && m_Tokens[i].m_Text == ")")
            {
                break;
            }
            continue;
        }
        if (i < m_Tokens.size() && m_Tokens[i].m_Text == ")")
        {
            break;
        }
        valid = false;
        break;
    }
    if (valid && i < m_Tokens.size() && m_Tokens[i].m_Text == ")")
    {
        if (i + 1 < m_Tokens.size())
        {
            if (m_Tokens[i + 1].m_Text == "=>")
            {
                return ShorthandClosureForm::Parenthesized;
            }
            if (m_Tokens[i + 1].m_Text == ":" && k_ReturnTypeArrowFollows(i + 1))
            {
                return ShorthandClosureForm::InvalidHeader;
            }
        }
        return ShorthandClosureForm::None;
    }
    // Near-miss check: typed or modified parameter header `(...) =>` or
    // return-typed header `(...): R =>`.
    size_t parenDepth = 1;
    size_t bracketDepth = 0;
    size_t topCommas = 0;
    bool sawTypeOrMod = false;
    const size_t k_Limit = std::min(m_Tokens.size(), m_Position + k_MaxScanTokens);
    for (size_t j = m_Position; j < k_Limit; ++j)
    {
        const auto& tok = m_Tokens[j];
        if (tok.m_Kind == Token::Kind::End || tok.m_Text == "{" || tok.m_Text == "}" ||
            (tok.m_Text == ";" && bracketDepth == 0))
        {
            return ShorthandClosureForm::None;
        }
        if (tok.m_Text == "(")
        {
            ++parenDepth;
        }
        else if (tok.m_Text == ")")
        {
            --parenDepth;
            if (parenDepth == 0)
            {
                if (bracketDepth == 0 && j + 1 < m_Tokens.size())
                {
                    if (sawTypeOrMod && m_Tokens[j + 1].m_Text == "=>")
                    {
                        return ShorthandClosureForm::InvalidHeader;
                    }
                    if (m_Tokens[j + 1].m_Text == ":" && k_ReturnTypeArrowFollows(j + 1))
                    {
                        return ShorthandClosureForm::InvalidHeader;
                    }
                }
                return ShorthandClosureForm::None;
            }
        }
        else if (tok.m_Text == "[")
        {
            ++bracketDepth;
        }
        else if (tok.m_Text == "]")
        {
            if (bracketDepth == 0)
            {
                return ShorthandClosureForm::None;
            }
            --bracketDepth;
        }
        else if (parenDepth == 1 && bracketDepth == 0)
        {
            if (tok.m_Text == ",")
            {
                if (++topCommas > k_MaxParams)
                {
                    return ShorthandClosureForm::None;
                }
            }
            else if ((tok.m_Text == ":" && j > m_Position && m_Tokens[j - 1].m_Kind == Token::Kind::Word) ||
                     (tok.m_Kind == Token::Kind::Word &&
                      (tok.m_Text == "var" || tok.m_Text == "pin" || tok.m_Text == "params" || tok.m_Text == "move")))
            {
                sawTypeOrMod = true;
            }
        }
    }
    return ShorthandClosureForm::None;
}

auto Parser::ParseShorthandClosure(const Token& first, bool parenthesized, std::string_view inlineHint,
                                   size_t spanStart) -> E
{
    Function f;
    f.m_Name = "$closure" + std::to_string(m_ClosureCount++);
    f.m_Span = first.m_Span;
    if (spanStart != SIZE_MAX)
    {
        f.m_Span.m_Start = spanStart;
    }
    f.m_Closure = true;
    if (!inlineHint.empty())
    {
        f.m_InlineHint = std::string(inlineHint);
    }
    f.m_ClosureOuter = m_LocalNames;
    auto savedTypes = m_TypeParameterNames;
    const auto k_SavedLocals = m_LocalNames;
    auto outerGenerics = m_EnclosingGenerics;
    for (const auto& name : savedTypes)
    {
        if (std::ranges::none_of(outerGenerics,
                                 [&](const GenericParam& g)
                                 {
                                     return g.m_Name == name;
                                 }))
        {
            GenericParam owner;
            owner.m_Name = name;
            owner.m_Span = first.m_Span;
            outerGenerics.push_back(std::move(owner));
        }
    }
    const auto k_Restore = [&]
    {
        m_TypeParameterNames = std::move(savedTypes);
        m_LocalNames = k_SavedLocals;
        m_EnclosingGenerics = std::move(outerGenerics);
    };
    const auto k_AddParam = [&](const Token& paramTok) -> bool
    {
        const bool k_Discard = paramTok.m_Text == "_";
        const bool k_Duplicate = std::ranges::any_of(f.m_Parameters,
                                                     [&](const Parameter& existing)
                                                     {
                                                         return existing.m_Name == paramTok.m_Text;
                                                     });
        if (!k_Discard && k_Duplicate)
        {
            Fail("E0101", "duplicate parameter '" + paramTok.m_Text + "'", paramTok.m_Span);
            return false;
        }
        Parameter param;
        param.m_Name =
            (k_Discard && k_Duplicate) ? "$discard" + std::to_string(f.m_Parameters.size()) : paramTok.m_Text;
        param.m_Type = Type{""};
        param.m_Span = paramTok.m_Span;
        f.m_Parameters.push_back(std::move(param));
        return true;
    };
    if (parenthesized)
    {
        Mark(first, SyntaxLayout::Role::List);
        if (!At(")"))
        {
            do
            {
                const auto k_Param = ParseIdentifier();
                if (m_Stopped || !k_AddParam(k_Param))
                {
                    k_Restore();
                    return {};
                }
            } while (Eat(",") && !At(")"));
        }
        Need(")");
        if (m_Stopped)
        {
            k_Restore();
            return {};
        }
    }
    else if (!k_AddParam(first))
    {
        k_Restore();
        return {};
    }
    const size_t k_FirstToken = m_Position;
    m_TypeParameterNames = std::move(savedTypes);
    m_EnclosingGenerics = outerGenerics;
    for (const auto& p : f.m_Parameters)
    {
        m_LocalNames.push_back(p.m_Name);
    }
    const bool k_BlockBody =
        At("=>") && !m_TypeRemainder && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "{";
    if (k_BlockBody)
    {
        Take();
        f.m_InferClosureResult = false;
        f.m_ExpressionBody = false;
        f.m_Result = Type{""};
        f.m_Body = ParseBlock();
    }
    else
    {
        f.m_InferClosureResult = true;
        f.m_Body = ParseExpressionBody(f, true);
    }
    m_LocalNames = k_SavedLocals;
    if (m_Stopped)
    {
        return {};
    }
    for (size_t i = k_FirstToken; i < m_Position && f.m_Generics.empty(); ++i)
    {
        if (m_Tokens[i].m_Kind == Token::Kind::Word && std::ranges::any_of(outerGenerics,
                                                                           [&](const GenericParam& g)
                                                                           {
                                                                               return g.m_Name == m_Tokens[i].m_Text;
                                                                           }))
        {
            f.m_Generics = outerGenerics;
        }
    }
    f.m_Span.m_End = f.m_Body->m_Span.m_End;
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = f.m_Name;
    name->m_Span = f.m_Span;
    m_Closures.push_back(std::move(f));
    return name;
}

auto Parser::ParseClosureLiteral(const Token& t, bool asyncClosure, size_t spanStart, std::string_view inlineHint) -> E
{
    // R4d d4 (D751): `fn [move a, move b](..)` moves (copies, when copyable) each
    // named enclosing binding into the closure's env; only `move` entries exist
    // (spec 11).
    std::vector<std::string> moves;
    if (Eat("["))
    {
        while (!At("]"))
        {
            if (!Eat("move"))
            {
                Fail("E0003",
                     "a closure capture list holds only 'move name' entries (other "
                     "captures borrow implicitly)",
                     Peek().m_Span);
                return {};
            }
            const auto k_Name = ParseIdentifier();
            if (m_Stopped)
            {
                return {};
            }
            if (std::ranges::find(m_LocalNames, k_Name.m_Text) == m_LocalNames.end())
            {
                Fail("E0100", "closure capture '" + k_Name.m_Text + "' names no enclosing parameter or local",
                     k_Name.m_Span);
                return {};
            }
            if (std::ranges::find(moves, k_Name.m_Text) != moves.end())
            {
                Fail("E0003", "closure captures '" + k_Name.m_Text + "' twice", k_Name.m_Span);
                return {};
            }
            moves.push_back(k_Name.m_Text);
            if (!Eat(","))
            {
                break;
            }
        }
        Need("]");
        if (m_Stopped)
        {
            return {};
        }
    }
    if (!At("(") && !At("<"))
    {
        Fail("E0003", "expected '(' after 'fn' in a closure literal", Peek().m_Span);
        return {};
    }
    Function f;
    f.m_ClosureMoves = std::move(moves);
    f.m_Name = "$closure" + std::to_string(m_ClosureCount++);
    f.m_Span = t.m_Span;
    if (spanStart != SIZE_MAX)
    {
        f.m_Span.m_Start = spanStart;
    }
    f.m_Closure = true;
    f.m_AsyncFunction = asyncClosure;
    if (!inlineHint.empty())
    {
        f.m_InlineHint = std::string(inlineHint);
    }
    f.m_ClosureOuter = m_LocalNames;
    auto savedTypes = m_TypeParameterNames;
    const auto k_SavedLocals = m_LocalNames;
    auto outerGenerics = m_EnclosingGenerics;
    // The owner's declaration may follow the method. Name-only entries suffice
    // for this lexical decision. Declaration replaces the entire list with the
    // method's actual ordered binders, including inherited and added bounds.
    for (const auto& name : savedTypes)
    {
        if (std::ranges::none_of(outerGenerics,
                                 [&](const GenericParam& g)
                                 {
                                     return g.m_Name == name;
                                 }))
        {
            GenericParam owner;
            owner.m_Name = name;
            owner.m_Span = t.m_Span;
            outerGenerics.push_back(std::move(owner));
        }
    }
    const size_t k_FirstToken = m_Position;
    ParseSignature(f);
    if (m_Stopped)
    {
        m_TypeParameterNames = std::move(savedTypes);
        m_LocalNames = k_SavedLocals;
        m_EnclosingGenerics = std::move(outerGenerics);
        return {};
    }
    if (!f.m_Generics.empty())
    {
        m_TypeParameterNames = std::move(savedTypes);
        m_LocalNames = k_SavedLocals;
        m_EnclosingGenerics = std::move(outerGenerics);
        Fail("E0003", "a closure cannot declare type parameters; use a named fn", t.m_Span);
        return {};
    }
    if (!f.m_Parameters.empty() && f.m_Parameters.back().m_Params)
    {
        m_TypeParameterNames = std::move(savedTypes);
        m_LocalNames = k_SavedLocals;
        m_EnclosingGenerics = std::move(outerGenerics);
        Fail("E0124", "a closure cannot take a `params` parameter; use a named fn", f.m_Parameters.back().m_Span);
        return {};
    }
    m_TypeParameterNames = std::move(savedTypes);
    m_EnclosingGenerics = outerGenerics;
    for (const auto& p : f.m_Parameters)
    {
        // A capture the parameter shadows would be silently dropped by the checker
        // scan.
        if (std::ranges::find(f.m_ClosureMoves, p.m_Name) != f.m_ClosureMoves.end())
        {
            m_LocalNames = k_SavedLocals;
            Fail("E0100", "closure capture '" + p.m_Name + "' is shadowed by a parameter", p.m_Span);
            return {};
        }
        m_LocalNames.push_back(p.m_Name);
    }
    if (At("=>"))
    {
        f.m_Body = ParseExpressionBody(f, true);
    }
    else if (At("{"))
    {
        f.m_Body = ParseBlock();
    }
    else
    {
        m_LocalNames = k_SavedLocals;
        Fail("E0003", "expected a closure body: '{ .. }' or '=> expression'", Peek().m_Span);
        return {};
    }
    m_LocalNames = k_SavedLocals;
    if (m_Stopped)
    {
        return {};
    }
    // d3 slice 7 (D755): a literal naming an enclosing type parameter (`fn(y: T):
    // T`) is generic over all of them; the checker makes a capturing one generic
    // too.
    for (size_t i = k_FirstToken; i < m_Position && f.m_Generics.empty(); ++i)
    {
        if (m_Tokens[i].m_Kind == Token::Kind::Word && std::ranges::any_of(outerGenerics,
                                                                           [&](const GenericParam& g)
                                                                           {
                                                                               return g.m_Name == m_Tokens[i].m_Text;
                                                                           }))
        {
            f.m_Generics = outerGenerics;
        }
    }
    f.m_Span.m_End = f.m_Body->m_Span.m_End;
    auto name = MakeExpr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = f.m_Name;
    name->m_Span = f.m_Span;
    m_Closures.push_back(std::move(f));
    return name;
}

auto Parser::ParseExpressionBody(Function& f, bool closure) -> S
{
    const auto k_Arrow = Need("=>");
    if (m_Stopped)
    {
        return {};
    }
    if (At("{"))
    {
        Fail("E0003", "an expression body cannot be a block; use a block body without '=>'", Peek().m_Span);
        return {};
    }
    auto statement = MakeStmt();
    statement->m_Span.m_Start = Peek().m_Span.m_Start;
    const bool k_PlainVoid = f.m_Result.m_Form == Type::Form::Named && !f.m_Result.m_Args &&
                             (f.m_Result.m_Name == "void" || f.m_Result.m_Name == "never");
    statement->m_Kind = k_PlainVoid ? Stmt::Kind::Expression : Stmt::Kind::Return;
    statement->m_Expr = ParseExpression();
    if (m_Stopped)
    {
        return {};
    }
    // A closure's `=> e` ends with the expression (the enclosing statement owns
    // the `;`).
    const auto k_End = closure ? statement->m_Expr->m_Span.m_End : Need(";").m_Span.m_End;
    if (m_Stopped)
    {
        return {};
    }
    statement->m_Span.m_End = k_End;
    auto b = MakeStmt();
    b->m_Kind = Stmt::Kind::Block;
    b->m_Span = {k_Arrow.m_Span.m_Start, k_End};
    b->m_Statements.push_back(std::move(statement));
    f.m_ExpressionBody = true;
    return b;
}

} // namespace Agni::SyntaxInternal
