#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

namespace
{
auto RangePatternAt(const std::vector<Token>& tokens, size_t start, LanguageMode mode) -> bool
{
    if (start >= tokens.size() || tokens[start].m_Kind != Token::Kind::Word || ReservedWord(tokens[start].m_Text))
    {
        return false;
    }
    size_t idx = start + 1;
    if (mode == LanguageMode::Beta2026)
    {
        while (idx + 1 < tokens.size() && tokens[idx].m_Text == "::" && tokens[idx + 1].m_Kind == Token::Kind::Word &&
               !ReservedWord(tokens[idx + 1].m_Text))
        {
            idx += 2;
        }
    }
    return idx < tokens.size() && (tokens[idx].m_Text == ".." || tokens[idx].m_Text == "..=");
}
} // namespace

auto Parser::QualifiedStructPatternFollows() const -> bool
{
    if (m_LanguageMode != LanguageMode::Beta2026)
    {
        return true;
    }
    size_t i = m_Position;
    if (i >= m_Tokens.size() || m_Tokens[i].m_Kind != Token::Kind::Word || ReservedWord(m_Tokens[i].m_Text))
    {
        return false;
    }
    ++i;
    bool hasQualifier = false;
    while (i + 1 < m_Tokens.size() && m_Tokens[i].m_Text == "::" && m_Tokens[i + 1].m_Kind == Token::Kind::Word)
    {
        hasQualifier = true;
        i += 2;
    }
    if (!hasQualifier || i >= m_Tokens.size())
    {
        return false;
    }
    return m_Tokens[i].m_Text == "<";
}

auto Parser::ParseValuePatterns() -> std::vector<MatchValuePattern>
{
    std::vector<MatchValuePattern> list;
    if (m_Stopped)
    {
        return list;
    }
    do
    {
        MatchValuePattern pattern;
        pattern.m_Span.m_Start = Peek().m_Span.m_Start;
        pattern.m_Low = ParsePatternLiteral();
        if (m_Stopped)
        {
            return {};
        }
        if (Eat(".."))
        {
            pattern.m_Exclusive = true;
            pattern.m_High = ParsePatternLiteral();
        }
        else if (Eat("..="))
        {
            pattern.m_High = ParsePatternLiteral();
        }
        if (m_Stopped)
        {
            return {};
        }
        pattern.m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        list.push_back(std::move(pattern));
    } while (Eat("|"));
    return list;
}

auto Parser::ParseMatchPattern(std::vector<std::string>& outBindings) -> std::shared_ptr<MatchPattern>
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return nullptr;
    }
    auto p = std::make_shared<MatchPattern>();
    if (Eat("_"))
    {
        p->m_Kind = MatchPattern::Kind::Wildcard;
        p->m_Span = m_Tokens[m_Position - 1].m_Span;
        return p;
    }
    if (Eat("true") || Eat("false"))
    {
        p->m_Kind = MatchPattern::Kind::Bool;
        p->m_Span = m_Tokens[m_Position - 1].m_Span;
        p->m_BoolVal = m_Tokens[m_Position - 1].m_Text == "true";
        return p;
    }
    if (At("-") || Peek().m_Kind == Token::Kind::Number || Peek().m_Kind == Token::Kind::Char ||
        RangePatternAt(m_Tokens, m_Position, m_LanguageMode))
    {
        p->m_Kind = MatchPattern::Kind::Value;
        p->m_Span.m_Start = Peek().m_Span.m_Start;
        p->m_Values = ParseValuePatterns();
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        return p;
    }
    if (At("("))
    {
        p->m_Kind = MatchPattern::Kind::Tuple;
        const auto k_Opening = Need("(");
        if (m_Stopped)
        {
            return nullptr;
        }
        Mark(k_Opening, SyntaxLayout::Role::List);
        if (At(")"))
        {
            Fail("E0003", "a tuple pattern needs at least 2 elements",
                 Span{k_Opening.m_Span.m_Start, Peek().m_Span.m_End});
            return nullptr;
        }
        while (!At(")"))
        {
            if (Eat(".."))
            {
                p->m_Rest = true;
                if (Eat(",") && !At(")"))
                {
                    Fail("E0003", "'..' must be the last element of a tuple pattern", Peek().m_Span);
                    return nullptr;
                }
                break;
            }
            const size_t k_Idx = p->m_Arity++;
            const auto k_Sub = ParseMatchPattern(outBindings);
            if (m_Stopped)
            {
                return nullptr;
            }
            p->m_Entries.push_back(MatchPattern::Entry{std::to_string(k_Idx), k_Sub->m_Span, k_Sub});
            if (!Eat(","))
            {
                break;
            }
        }
        const auto k_Closing = Need(")");
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Span = {k_Opening.m_Span.m_Start, k_Closing.m_Span.m_End};
        if (p->m_Arity == 0)
        {
            Fail("E0003", "expected a match pattern instead of '(..)'", p->m_Span);
            return nullptr;
        }
        if (p->m_Arity == 1 && !p->m_Rest)
        {
            Fail("E0003",
                 "a single-element tuple pattern is not valid (tuples have at least "
                 "2 elements)",
                 p->m_Span);
            return nullptr;
        }
        return p;
    }
    if (QualifiedVariantPatternFollows() && !QualifiedStructPatternFollows() &&
        !RangePatternAt(m_Tokens, m_Position, m_LanguageMode))
    {
        p->m_Kind = MatchPattern::Kind::Variant;
        p->m_Span.m_Start = Peek().m_Span.m_Start;
        p->m_Name = ParsePath();
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        if (Eat("{"))
        {
            MarkPrevious(SyntaxLayout::Role::List);
            while (!At("}"))
            {
                if (Eat(".."))
                {
                    p->m_Rest = true;
                    if (Eat(",") && !At("}"))
                    {
                        Fail("E0003", "'..' must be the last item in a variant pattern", Peek().m_Span);
                        return nullptr;
                    }
                    break;
                }
                const auto k_Field = ParseIdentifier();
                if (m_Stopped)
                {
                    return nullptr;
                }
                if (Eat(":"))
                {
                    const auto k_Sub = ParseMatchPattern(outBindings);
                    if (m_Stopped)
                    {
                        return nullptr;
                    }
                    p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Sub});
                }
                else
                {
                    const auto k_Leaf = std::make_shared<MatchPattern>();
                    k_Leaf->m_Kind = MatchPattern::Kind::Binding;
                    k_Leaf->m_Span = k_Field.m_Span;
                    k_Leaf->m_Name = k_Field.m_Text;
                    outBindings.push_back(k_Field.m_Text);
                    p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Leaf});
                }
                if (!Eat(","))
                {
                    break;
                }
            }
            const auto k_Rbrace = Need("}");
            if (m_Stopped)
            {
                return nullptr;
            }
            p->m_Span.m_End = k_Rbrace.m_Span.m_End;
        }
        return p;
    }
    if (At("{") || TypedStructPatternFollows())
    {
        p->m_Kind = MatchPattern::Kind::Struct;
        p->m_Span.m_Start = Peek().m_Span.m_Start;
        if (!At("{"))
        {
            p->m_StructType = ParseType();
            if (m_Stopped)
            {
                return nullptr;
            }
        }
        const auto k_Opening = Need("{");
        if (m_Stopped)
        {
            return nullptr;
        }
        Mark(k_Opening, SyntaxLayout::Role::List);
        while (!At("}"))
        {
            if (Eat(".."))
            {
                p->m_Rest = true;
                if (Eat(",") && !At("}"))
                {
                    Fail("E0003", "'..' must be the last item in a struct pattern", Peek().m_Span);
                    return nullptr;
                }
                break;
            }
            if (At("var"))
            {
                Fail("E0003", "match bindings are immutable (omit `var`)", Peek().m_Span);
                return nullptr;
            }
            const auto k_Field = ParseIdentifier();
            if (m_Stopped)
            {
                return nullptr;
            }
            if (Eat(":"))
            {
                const auto k_Sub = ParseMatchPattern(outBindings);
                if (m_Stopped)
                {
                    return nullptr;
                }
                p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Sub});
            }
            else
            {
                const auto k_Leaf = std::make_shared<MatchPattern>();
                k_Leaf->m_Kind = MatchPattern::Kind::Binding;
                k_Leaf->m_Span = k_Field.m_Span;
                k_Leaf->m_Name = k_Field.m_Text;
                outBindings.push_back(k_Field.m_Text);
                p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Leaf});
            }
            if (!Eat(","))
            {
                break;
            }
        }
        const auto k_Closing = Need("}");
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Span.m_End = k_Closing.m_Span.m_End;
        return p;
    }
    if (ResultPatternFollows())
    {
        // `ok(p)` / `err(p)` / `ok()`: the payload is the variant's one `payload`
        // field.
        p->m_Kind = MatchPattern::Kind::Variant;
        const auto k_Word = Take();
        p->m_Span.m_Start = k_Word.m_Span.m_Start;
        p->m_Name = k_Word.m_Text;
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return nullptr;
        }
        Mark(k_Lparen, SyntaxLayout::Role::Tight);
        if (!At(")"))
        {
            const auto k_Sub = ParseMatchPattern(outBindings);
            if (m_Stopped)
            {
                return nullptr;
            }
            p->m_Entries.push_back(MatchPattern::Entry{"payload", k_Sub->m_Span, k_Sub});
        }
        const auto k_Rparen = Need(")");
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Span.m_End = k_Rparen.m_Span.m_End;
        return p;
    }
    if (At("."))
    {
        // `.v` / `.v { f, f: p }`: the same payload forms as a variant arm
        // (D-C221).
        p->m_Kind = MatchPattern::Kind::Variant;
        const auto k_Dot = Need(".");
        if (m_Stopped)
        {
            return nullptr;
        }
        Mark(k_Dot, SyntaxLayout::Role::Prefix);
        p->m_Span.m_Start = k_Dot.m_Span.m_Start;
        const auto k_Name = ParseIdentifier();
        if (m_Stopped)
        {
            return nullptr;
        }
        p->m_Name = '.' + k_Name.m_Text;
        p->m_Span.m_End = k_Name.m_Span.m_End;
        if (Eat("{"))
        {
            MarkPrevious(SyntaxLayout::Role::List);
            while (!At("}"))
            {
                if (Eat(".."))
                {
                    p->m_Rest = true;
                    if (Eat(",") && !At("}"))
                    {
                        Fail("E0003", "'..' must be the last item in a variant pattern", Peek().m_Span);
                        return nullptr;
                    }
                    break;
                }
                const auto k_Field = ParseIdentifier();
                if (m_Stopped)
                {
                    return nullptr;
                }
                if (Eat(":"))
                {
                    const auto k_Sub = ParseMatchPattern(outBindings);
                    if (m_Stopped)
                    {
                        return nullptr;
                    }
                    p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Sub});
                }
                else
                {
                    const auto k_Leaf = std::make_shared<MatchPattern>();
                    k_Leaf->m_Kind = MatchPattern::Kind::Binding;
                    k_Leaf->m_Span = k_Field.m_Span;
                    k_Leaf->m_Name = k_Field.m_Text;
                    outBindings.push_back(k_Field.m_Text);
                    p->m_Entries.push_back(MatchPattern::Entry{k_Field.m_Text, k_Field.m_Span, k_Leaf});
                }
                if (!Eat(","))
                {
                    break;
                }
            }
            const auto k_Rbrace = Need("}");
            if (m_Stopped)
            {
                return nullptr;
            }
            p->m_Span.m_End = k_Rbrace.m_Span.m_End;
        }
        return p;
    }
    if (At("var"))
    {
        Fail("E0003", "match bindings are immutable (omit `var`)", Peek().m_Span);
        return nullptr;
    }
    const auto k_Id = ParseIdentifier();
    if (m_Stopped)
    {
        return nullptr;
    }
    if (k_Id.m_Text == "_")
    {
        p->m_Kind = MatchPattern::Kind::Wildcard;
        p->m_Span = k_Id.m_Span;
        return p;
    }
    p->m_Kind = MatchPattern::Kind::Binding;
    p->m_Span = k_Id.m_Span;
    p->m_Name = k_Id.m_Text;
    outBindings.push_back(k_Id.m_Text);
    return p;
}

template <typename Target>
void Parser::ParseVariantArmPattern(Target& out)
{
    out.m_Span.m_Start = Peek().m_Span.m_Start;
    if (At("ok") || At("err"))
    {
        out.m_Positional = true;
        out.m_Variant = '.' + Take().m_Text;
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return;
        }
        Mark(k_Lparen, SyntaxLayout::Role::Tight);
        if (!At(")"))
        {
            out.m_Fields.push_back("payload");
            if (SubPatternFollows())
            {
                auto sub = ParseMatchPattern(out.m_Bindings);
                if (m_Stopped)
                {
                    return;
                }
                out.m_PayloadPatterns.push_back(std::move(sub));
            }
            else
            {
                const auto k_B = ParseIdentifier();
                if (m_Stopped)
                {
                    return;
                }
                out.m_Bindings.push_back(k_B.m_Text);
            }
        }
        Need(")");
    }
    else if (At(".") || QualifiedVariantPatternFollows())
    {
        if (At("."))
        {
            const auto k_Dot = Need(".");
            if (m_Stopped)
            {
                return;
            }
            Mark(k_Dot, SyntaxLayout::Role::Prefix);
            const auto k_Vname = ParseIdentifier();
            if (m_Stopped)
            {
                return;
            }
            out.m_Variant = '.' + k_Vname.m_Text;
        }
        else
        {
            out.m_Variant = ParsePath();
            if (m_Stopped)
            {
                return;
            }
        }
        if (Eat("{"))
        {
            MarkPrevious(SyntaxLayout::Role::List);
            bool hasSub = false;
            std::vector<std::shared_ptr<MatchPattern>> subPats;
            if (!At("}"))
            {
                do
                {
                    if (Eat(".."))
                    {
                        if (Eat(",") && !At("}"))
                        {
                            Fail("E0003", "'..' must be the last item in a variant pattern", Peek().m_Span);
                            return;
                        }
                        break;
                    }
                    const auto k_Field = ParseIdentifier();
                    if (m_Stopped)
                    {
                        return;
                    }
                    out.m_Fields.push_back(k_Field.m_Text);
                    if (Eat(":"))
                    {
                        if (SubPatternFollows())
                        {
                            hasSub = true;
                            auto sub = ParseMatchPattern(out.m_Bindings);
                            if (m_Stopped)
                            {
                                return;
                            }
                            subPats.push_back(std::move(sub));
                        }
                        else
                        {
                            const auto k_B = ParseIdentifier();
                            if (m_Stopped)
                            {
                                return;
                            }
                            out.m_Bindings.push_back(k_B.m_Text);
                            auto leaf = std::make_shared<MatchPattern>();
                            if (k_B.m_Text == "_")
                            {
                                leaf->m_Kind = MatchPattern::Kind::Wildcard;
                            }
                            else
                            {
                                leaf->m_Kind = MatchPattern::Kind::Binding;
                                leaf->m_Name = k_B.m_Text;
                            }
                            leaf->m_Span = k_B.m_Span;
                            subPats.push_back(std::move(leaf));
                        }
                    }
                    else
                    {
                        out.m_Bindings.push_back(k_Field.m_Text);
                        auto leaf = std::make_shared<MatchPattern>();
                        leaf->m_Kind = MatchPattern::Kind::Binding;
                        leaf->m_Name = k_Field.m_Text;
                        leaf->m_Span = k_Field.m_Span;
                        subPats.push_back(std::move(leaf));
                    }
                } while (Eat(",") && !At("}"));
            }
            Need("}");
            if (m_Stopped)
            {
                return;
            }
            if (hasSub)
            {
                out.m_PayloadPatterns = std::move(subPats);
            }
        }
    }
    else
    {
        Need(".");
        return;
    }
    if (m_Stopped)
    {
        return;
    }
    out.m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
}

auto Parser::SortedBindingNames(const std::vector<std::string>& raw, bool& hasDuplicate) -> std::vector<std::string>
{
    std::vector<std::string> names;
    hasDuplicate = false;
    for (const auto& b : raw)
    {
        if (b != "_")
        {
            names.push_back(b);
        }
    }
    std::sort(names.begin(), names.end());
    for (size_t i = 1; i < names.size(); ++i)
    {
        if (names[i] == names[i - 1])
        {
            hasDuplicate = true;
        }
    }
    return names;
}

void Parser::ParseMatchPattern(MatchArm& arm)
{
    if (m_Stopped)
    {
        return;
    }
    const auto k_PathValue = [&](const std::string& raw, Span span) -> MatchValuePattern
    {
        std::string norm = raw;
        size_t segs = 0;
        size_t pos = 0;
        while ((pos = norm.find("::", pos)) != std::string::npos)
        {
            norm.replace(pos, 2, ".");
            ++pos;
            ++segs;
        }
        if (segs == 0)
        {
            segs = static_cast<size_t>(std::count(norm.begin(), norm.end(), '.'));
        }
        auto expr = MakeExpr();
        expr->m_Kind = Expr::Kind::Name;
        expr->m_Text = std::move(norm);
        expr->m_Span = span;
        expr->m_ModuleSegments = segs;
        expr->m_TypeLevelPath = m_LanguageMode == LanguageMode::Beta2026 && segs > 0;
        MatchValuePattern vp;
        vp.m_Span = span;
        vp.m_Low = std::move(expr);
        return vp;
    };
    if (Eat("_"))
    {
        arm.m_Wildcard = true;
        if (At("|"))
        {
            Fail("E0003", "alternative `|` patterns cannot follow `_`", Peek().m_Span);
            return;
        }
    }
    else if (At("ok") || At("err") || At(".") ||
             (QualifiedVariantPatternFollows() && !QualifiedStructPatternFollows() &&
              !RangePatternAt(m_Tokens, m_Position, m_LanguageMode)))
    {
        ParseVariantArmPattern(arm);
        if (m_Stopped)
        {
            return;
        }
        if (At("|"))
        {
            bool dup0 = false;
            const auto k_BaseNames = SortedBindingNames(arm.m_Bindings, dup0);
            if (dup0)
            {
                Fail("E0101", "duplicate binding name in `|` match pattern", arm.m_Span);
                return;
            }
            const auto k_CanConvertToValues = [&]() -> bool
            {
                if (arm.m_Positional || !arm.m_Fields.empty() || arm.m_Variant.empty() || arm.m_Variant.front() == '.')
                {
                    return false;
                }
                return std::all_of(arm.m_Alternatives.begin(), arm.m_Alternatives.end(),
                                   [](const auto& a)
                                   {
                                       return !a.m_Positional && a.m_Fields.empty() && !a.m_Variant.empty() &&
                                              a.m_Variant.front() != '.';
                                   });
            };
            while (Eat("|"))
            {
                const bool k_ValueFollows = At("-") || Peek().m_Kind == Token::Kind::Number ||
                                            Peek().m_Kind == Token::Kind::Char || At("true") || At("false") ||
                                            (Peek().m_Kind == Token::Kind::Word && !ReservedWord(Peek().m_Text) &&
                                             !QualifiedVariantPatternFollows()) ||
                                            RangePatternAt(m_Tokens, m_Position, m_LanguageMode);
                if (k_ValueFollows && k_CanConvertToValues())
                {
                    arm.m_Values.push_back(k_PathValue(arm.m_Variant, arm.m_Span));
                    for (const auto& prev : arm.m_Alternatives)
                    {
                        arm.m_Values.push_back(k_PathValue(prev.m_Variant, prev.m_Span));
                    }
                    arm.m_Variant.clear();
                    arm.m_Alternatives.clear();
                    auto rest = ParseValuePatterns();
                    if (m_Stopped)
                    {
                        return;
                    }
                    for (auto& v : rest)
                    {
                        arm.m_Values.push_back(std::move(v));
                    }
                    break;
                }
                if (!At("ok") && !At("err") && !At(".") &&
                    !(QualifiedVariantPatternFollows() && !QualifiedStructPatternFollows()))
                {
                    Fail("E0003",
                         m_LanguageMode == LanguageMode::Beta2026
                             ? "alternative `|` patterns after a variant must name `Type::variant`, `.variant`, "
                               "`ok(...)`, or `err(...)`"
                             : "alternative `|` patterns after a variant must name `.variant`, "
                               "`ok(...)`, or `err(...)`",
                         Peek().m_Span);
                    return;
                }
                MatchArm::PatternAlternative alt;
                ParseVariantArmPattern(alt);
                if (m_Stopped)
                {
                    return;
                }
                bool dupAlt = false;
                const auto k_AltNames = SortedBindingNames(alt.m_Bindings, dupAlt);
                if (dupAlt)
                {
                    Fail("E0101", "duplicate binding name in `|` match pattern", alt.m_Span);
                    return;
                }
                if (k_AltNames != k_BaseNames)
                {
                    Fail("E0102", "alternative patterns in `|` must bind the same names", alt.m_Span);
                    return;
                }
                arm.m_Alternatives.push_back(std::move(alt));
            }
        }
    }
    else if (At("(") || At("{") ||
             (TypedStructPatternFollows() && !RangePatternAt(m_Tokens, m_Position, m_LanguageMode)))
    {
        arm.m_IsStructPattern = true;
        arm.m_Pattern = ParseMatchPattern(arm.m_Bindings);
        if (m_Stopped)
        {
            return;
        }
        if (At("|"))
        {
            Fail("E0003", "alternative `|` patterns are not supported on tuple/struct patterns", Peek().m_Span);
            return;
        }
    }
    else if (Peek().m_Kind == Token::Kind::Text)
    {
        const auto k_ParseTextLiteral = [&]() -> bool
        {
            if (Peek().m_Kind != Token::Kind::Text)
            {
                Fail("E0003", "expected string literal after `|` in text match pattern", Peek().m_Span);
                return false;
            }
            const auto k_Tok = Take();
            if (k_Tok.m_Text.empty() || k_Tok.m_Text.front() != '"')
            {
                if (!k_Tok.m_Text.empty() && k_Tok.m_Text.front() == '$')
                {
                    Fail("E0003", "interpolated string literals cannot be used in match patterns", k_Tok.m_Span);
                }
                else if (!k_Tok.m_Text.empty() && k_Tok.m_Text.front() == 'b')
                {
                    Fail("E0003", "byte string literals cannot be used in match patterns", k_Tok.m_Span);
                }
                else if (!k_Tok.m_Text.empty() && (k_Tok.m_Text.front() == 'c' || k_Tok.m_Text.front() == 'w'))
                {
                    Fail("E0003", "C/wide string literals cannot be used in match patterns", k_Tok.m_Span);
                }
                else
                {
                    Fail("E0003", "unsupported string literal in match pattern", k_Tok.m_Span);
                }
                return false;
            }
            auto value = MakeExpr();
            value->m_Kind = Expr::Kind::Integer;
            value->m_Literal = Expr::Literal::Text;
            value->m_Span = k_Tok.m_Span;
            m_TextLiterals = true;
            if (!TryDecodeText(m_Source, k_Tok, value->m_Text))
            {
                m_Stopped = true;
                return false;
            }
            if (At("..") || At("..="))
            {
                Fail("E0003", "range patterns are not supported for string literals", Peek().m_Span);
                return false;
            }
            MatchValuePattern pattern;
            pattern.m_Span = k_Tok.m_Span;
            pattern.m_Low = std::move(value);
            arm.m_Values.push_back(std::move(pattern));
            return true;
        };
        if (!k_ParseTextLiteral())
        {
            return;
        }
        while (!m_Stopped && Eat("|"))
        {
            if (!k_ParseTextLiteral())
            {
                return;
            }
        }
    }
    else
    {
        // Integer / char literal, `a..=b` and half-open `a..b` (D-C220) range
        // patterns,
        // `|`-separated (D650).
        arm.m_Values = ParseValuePatterns();
    }
}

auto Parser::ParsePatternLiteral() -> E
{
    if (m_Stopped)
    {
        return {};
    }
    const auto k_Start = Peek().m_Span.m_Start;
    const bool k_Negative = Eat("-");
    auto t = Take();
    if (!k_Negative && t.m_Kind == Token::Kind::Word && (t.m_Text == "true" || t.m_Text == "false") && !At("="))
    {
        auto value = MakeExpr();
        value->m_Kind = Expr::Kind::Boolean;
        value->m_Text = t.m_Text;
        value->m_Span = t.m_Span;
        return value;
    }
    if (t.m_Kind == Token::Kind::Word && !ReservedWord(t.m_Text))
    {
        auto value = MakeExpr();
        value->m_Kind = Expr::Kind::Name;
        value->m_Text = t.m_Text;
        while (Eat("::"))
        {
            const auto k_Seg = ParseIdentifier();
            if (m_Stopped)
            {
                return {};
            }
            value->m_Text += '.' + k_Seg.m_Text;
            ++value->m_ModuleSegments;
            if (m_LanguageMode == LanguageMode::Beta2026)
            {
                value->m_TypeLevelPath = true;
            }
        }
        value->m_Span = {t.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
        if (!k_Negative)
        {
            return value;
        }
        auto unary = MakeExpr();
        unary->m_Kind = Expr::Kind::Unary;
        unary->m_Text = "-";
        unary->m_Span = {k_Start, value->m_Span.m_End};
        unary->m_Args.push_back(std::move(value));
        return unary;
    }
    if (t.m_Kind != Token::Kind::Number && t.m_Kind != Token::Kind::Char)
    {
        Fail("E0003", "expected a pattern: `_`, `.variant`, or an integer / char literal", t.m_Span);
        return {};
    }
    if (k_Negative && t.m_Kind == Token::Kind::Char)
    {
        Fail("E0003", "negative char literal: a char or byte pattern cannot be negated", {k_Start, t.m_Span.m_End});
        return {};
    }
    auto value = MakeExpr();
    value->m_Kind = Expr::Kind::Integer;
    value->m_Text = t.m_Text;
    if (t.m_Kind == Token::Kind::Char)
    {
        value->m_Literal = t.m_Text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
        size_t at = t.m_Span.m_Start;
        uint32_t ch = 0;
        if (!TryScanCharLiteral(m_Source, at, ch))
        {
            m_Stopped = true;
            return {};
        }
        value->m_Text = std::to_string(ch);
    }
    value->m_Span = t.m_Span;
    if (!k_Negative)
    {
        return value;
    }
    auto unary = MakeExpr();
    unary->m_Kind = Expr::Kind::Unary;
    unary->m_Text = "-";
    unary->m_Span = {k_Start, t.m_Span.m_End};
    unary->m_Args.push_back(std::move(value));
    return unary;
}

} // namespace Agni::SyntaxInternal
