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
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::LiteralNumber(const std::string& text) -> std::optional<unsigned long long>
{
    std::string digits;
    for (const char k_C : text)
    {
        if (k_C != '_')
        {
            digits += k_C;
        }
    }
    int base = 10;
    if (digits.size() > 2 && digits[0] == '0' && std::isalpha(static_cast<unsigned char>(digits[1])))
    {
        base = digits[1] == 'x' ? 16 : digits[1] == 'o' ? 8 : digits[1] == 'b' ? 2 : 0;
        digits.erase(0, 2);
    }
    if (base == 0 || digits.empty())
    {
        return std::nullopt;
    }
    unsigned long long value = 0;
    for (const char k_C : digits)
    {
        const int k_Digit = std::isdigit(static_cast<unsigned char>(k_C)) ? k_C - '0'
                            : std::isxdigit(static_cast<unsigned char>(k_C))
                                ? std::tolower(static_cast<unsigned char>(k_C)) - 'a' + 10
                                : base;
        if (k_Digit >= base ||
            value > (std::numeric_limits<unsigned long long>::max() - static_cast<unsigned>(k_Digit)) /
                        static_cast<unsigned>(base))
        {
            return std::nullopt;
        }
        value = value * static_cast<unsigned>(base) + static_cast<unsigned>(k_Digit);
    }
    return value;
}

auto Parser::DirectiveName(const BuiltinAnnotation& a) -> std::string
{
    if (a.m_Space == "lint" && a.m_Name == "deprecated")
    {
        return "@deprecated";
    }
    return "@" + a.m_Space + "::" + a.m_Name;
}

void Parser::ParseBuiltinAnnotation(const Token& start, const Token& space, bool bareDeprecated)
{
    BuiltinAnnotation a{bareDeprecated ? "lint" : space.m_Text, bareDeprecated ? "deprecated" : std::string{},
                        std::nullopt, std::nullopt, start.m_Span};
    Token name = space;
    if (!bareDeprecated)
    {
        Need("::");
        name = ParseIdentifier();
        if (m_Stopped)
        {
            return;
        }
        a.m_Name = name.m_Text;
    }
    const auto* entry = Annotations::Find(a.m_Space, a.m_Name);
    if (!entry)
    {
        if (a.m_Space == "layout" && a.m_Name == "cb_element")
        {
            FailNote("E0801", "annotation '@layout::cb_element' was removed", name.m_Span,
                     "use `@layout::gpu(...)` for GPU buffer layout checks instead");
            return;
        }
        if (m_ImportAliases.contains(space.m_Text))
        {
            const std::string k_NoteText = "'" + space.m_Text +
                                           "' is a reserved annotation namespace; alias the "
                                           "import (e.g. `import ... as my_" +
                                           space.m_Text + ";`) to use user annotations from it";
            FailNote("E0801", "unknown built-in annotation '" + DirectiveName(a) + "'", name.m_Span,
                     k_NoteText.c_str());
            return;
        }
        Fail("E0801", "unknown built-in annotation '" + DirectiveName(a) + "'", name.m_Span);
        return;
    }
    for (const auto& seen : m_Builtins)
    {
        if (seen.m_Space == a.m_Space && seen.m_Name == a.m_Name)
        {
            Fail("E0803", "repeated directive '" + DirectiveName(a) + "'", {start.m_Span.m_Start, name.m_Span.m_End});
            return;
        }
    }
    a.m_Span.m_End = name.m_Span.m_End;
    if (entry->m_Argument == Annotations::Argument::Deprecated)
    {
        if (At("("))
        {
            Mark(Take(), SyntaxLayout::Role::Tight);
            if (!At(")"))
            {
                if (Peek().m_Kind == Token::Kind::Text)
                {
                    std::string decoded;
                    if (!TryDecodeText(m_Source, Take(), decoded))
                    {
                        m_Stopped = true;
                        return;
                    }
                    a.m_Text = std::move(decoded);
                    if (At(","))
                    {
                        Fail("E0802",
                             "@deprecated(\"...\") takes one reason string; for named "
                             "fields write `@deprecated(since = \"...\", note = \"...\")`",
                             Peek().m_Span);
                        return;
                    }
                }
                else
                {
                    bool seenSince = false;
                    bool seenNote = false;
                    std::string sinceVal;
                    std::string noteVal;
                    do
                    {
                        if (Peek().m_Kind != Token::Kind::Word)
                        {
                            Fail("E0802",
                                 "@deprecated takes a string literal or named fields "
                                 "`since = \"...\", note = \"...\"`",
                                 Peek().m_Span);
                            return;
                        }
                        const auto k_Key = Take();
                        if (k_Key.m_Text != "since" && k_Key.m_Text != "note")
                        {
                            Fail("E0802",
                                 "unknown @deprecated field '" + k_Key.m_Text + "'; expected `since` or `note`",
                                 k_Key.m_Span);
                            return;
                        }
                        if (!Eat("="))
                        {
                            Fail("E0802", "@deprecated field '" + k_Key.m_Text + "' requires `= \"...\"`",
                                 Peek().m_Span);
                            return;
                        }
                        if (Peek().m_Kind != Token::Kind::Text)
                        {
                            Fail("E0802",
                                 "@deprecated '" + k_Key.m_Text +
                                     "' value must be a string "
                                     "literal",
                                 Peek().m_Span);
                            return;
                        }
                        std::string val;
                        if (!TryDecodeText(m_Source, Take(), val))
                        {
                            m_Stopped = true;
                            return;
                        }
                        if (k_Key.m_Text == "since")
                        {
                            if (seenSince)
                            {
                                Fail("E0802", "duplicate 'since' argument in @deprecated", k_Key.m_Span);
                                return;
                            }
                            seenSince = true;
                            sinceVal = std::move(val);
                        }
                        else
                        {
                            if (seenNote)
                            {
                                Fail("E0802", "duplicate 'note' argument in @deprecated", k_Key.m_Span);
                                return;
                            }
                            seenNote = true;
                            noteVal = std::move(val);
                        }
                    } while (Eat(",") && !At(")"));
                    if (seenSince || seenNote)
                    {
                        a.m_Text = seenNote ? std::move(noteVal) : std::string{};
                        if (seenSince)
                        {
                            a.m_MoreTexts.push_back(std::move(sinceVal));
                        }
                    }
                }
            }
            a.m_Span.m_End = Need(")").m_Span.m_End;
            if (m_Stopped)
            {
                return;
            }
        }
        m_Builtins.push_back(std::move(a));
        return;
    }
    bool parenthesized = false;
    if (At("("))
    {
        parenthesized = true;
        Mark(Take(), SyntaxLayout::Role::Tight);
        if (!At(")"))
        {
            const auto k_Argument = Take();
            if (k_Argument.m_Kind == Token::Kind::Number)
            {
                a.m_Number = LiteralNumber(k_Argument.m_Text);
                if (!a.m_Number)
                {
                    Fail("E0802", DirectiveName(a) + " takes an unsuffixed integer literal", k_Argument.m_Span);
                    return;
                }
            }
            else if (k_Argument.m_Kind == Token::Kind::Text)
            {
                std::string decoded;
                if (!TryDecodeText(m_Source, k_Argument, decoded))
                {
                    m_Stopped = true;
                    return;
                }
                a.m_Text = std::move(decoded);
            }
            else if (k_Argument.m_Kind == Token::Kind::Word)
            {
                // H3.1b3 (D702): a const item name, `m::NAME` across modules; the
                // checker folds it (and checks its range) before layouts.
                std::string constant = k_Argument.m_Text;
                Span constantSpan = k_Argument.m_Span;
                while (At("::"))
                {
                    Take();
                    const auto k_Part = ParseIdentifier();
                    if (m_Stopped)
                    {
                        return;
                    }
                    constant += "." + k_Part.m_Text;
                    constantSpan.m_End = k_Part.m_Span.m_End;
                }
                a.m_Constant = std::move(constant);
                a.m_ConstantSpan = constantSpan;
            }
            else
            {
                Fail("E0802", DirectiveName(a) + " takes an integer literal, a const name or a text",
                     k_Argument.m_Span);
                return;
            }
            // H7.4 / UA.1 / Test tags: FeatureList / TargetList / TagList take
            // comma-separated texts.
            while (entry &&
                   (entry->m_Argument == Annotations::Argument::FeatureList ||
                    entry->m_Argument == Annotations::Argument::TargetList ||
                    entry->m_Argument == Annotations::Argument::TagList) &&
                   a.m_Text && At(","))
            {
                Take();
                const auto k_More = Take();
                if (k_More.m_Kind != Token::Kind::Text)
                {
                    Fail("E0802",
                         DirectiveName(a) +
                             (entry->m_Argument == Annotations::Argument::TargetList ? " takes target names as texts"
                              : entry->m_Argument == Annotations::Argument::TagList  ? " takes tag names as texts"
                                                                                     : " takes feature names as texts"),
                         k_More.m_Span);
                    return;
                }
                std::string decoded;
                if (!TryDecodeText(m_Source, k_More, decoded))
                {
                    m_Stopped = true;
                    return;
                }
                a.m_MoreTexts.push_back(std::move(decoded));
                if (a.m_MoreTexts.size() > 255)
                { // + the first > 256 (list bound)
                    Fail("E0802",
                         DirectiveName(a) +
                             (entry->m_Argument == Annotations::Argument::TargetList ? " takes at most 256 targets"
                              : entry->m_Argument == Annotations::Argument::TagList  ? " takes at most 256 tags"
                                                                                     : " takes at most 256 features"),
                         k_More.m_Span);
                    return;
                }
            }
            if (At(","))
            {
                Fail("E0802", DirectiveName(a) + " takes at most one argument", Peek().m_Span);
                return;
            }
        }
        a.m_Span.m_End = Need(")").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
    }
    auto bad = [&](const std::string& message)
    {
        Fail("E0802", DirectiveName(a) + " " + message, a.m_Span);
    };
    const bool k_Numeric = entry->m_Argument == Annotations::Argument::PowerOfTwo ||
                           entry->m_Argument == Annotations::Argument::OptionalPowerOfTwo ||
                           entry->m_Argument == Annotations::Argument::BitWidth;
    if (a.m_Constant)
    {
        if (!k_Numeric)
        {
            bad("takes no const name");
            return;
        }
        m_Builtins.push_back(std::move(a)); // range checked when the checker folds it
        return;
    }
    const auto k_PowerOfTwo = [&]
    {
        const auto k_N = a.m_Number.value_or(0);
        if (!a.m_Number || k_N == 0 || (k_N & (k_N - 1)) != 0 || k_N > Annotations::k_MaxAlignment)
        {
            bad("takes a power of two from 1 to 2^32");
            return false;
        }
        return true;
    };
    switch (entry->m_Argument)
    {
    case Annotations::Argument::None:
        if (parenthesized)
        {
            bad("takes no argument");
            return;
        }
        break;
    case Annotations::Argument::PowerOfTwo:
        if (!k_PowerOfTwo())
        {
            return;
        }
        break;
    case Annotations::Argument::OptionalPowerOfTwo:
        if (parenthesized && !k_PowerOfTwo())
        {
            return;
        }
        break;
    case Annotations::Argument::BitWidth:
        // H3.3a: 0 and widths past the field type are E0842 (checker
        // check_bitfield).
        if (!a.m_Number)
        {
            bad("takes a bit width from 1 to the field's width");
            return;
        }
        break;
    case Annotations::Argument::Choice:
    {
        bool known = false;
        for (const auto k_Choice : entry->m_Choices)
        {
            known = known || (a.m_Text && *a.m_Text == k_Choice);
        }
        if (!known)
        {
            std::string list;
            for (const auto k_Choice : entry->m_Choices)
            {
                list += (list.empty() ? "\"" : ", \"") + std::string(k_Choice) + "\"";
            }
            bad("takes one of " + list);
            return;
        }
        break;
    }
    case Annotations::Argument::TargetValue:
    case Annotations::Argument::Deprecated:
        break; // handled before this switch
    case Annotations::Argument::EmbedPath:
        Fail("E0801",
             DirectiveName(a) + " is an expression (`let data = " + DirectiveName(a) +
                 "(\"file\");`), not a declaration directive",
             a.m_Span);
        return;
    case Annotations::Argument::FeatureList:
        // H7.4: names are checked against the target's table by the checker
        // (E0802).
        if (!a.m_Text)
        {
            bad("takes feature names as texts: "
                "`@codegen::target_feature(\"avx2\")`");
            return;
        }
        break;
    case Annotations::Argument::Symbol:
        // R6a.8: the symbol's spelling is checked with the declaration (E0603 /
        // E0611).
        if (!a.m_Text)
        {
            bad("takes the C symbol as a text: `@link::name(\"symbol\")`");
            return;
        }
        break;
    case Annotations::Argument::TargetList:
    {
        if (!a.m_Text)
        {
            bad("takes target names as texts: `@meta::annotation(\"field\")`");
            return;
        }
        std::set<std::string> seenTargets;
        const auto k_CheckTarget = [&](const std::string& targetText)
        {
            bool known = false;
            for (const auto k_Choice : entry->m_Choices)
            {
                if (targetText == k_Choice)
                {
                    known = true;
                    break;
                }
            }
            if (!known)
            {
                std::string list;
                for (const auto k_Choice : entry->m_Choices)
                {
                    list += (list.empty() ? "\"" : ", \"") + std::string(k_Choice) + "\"";
                }
                bad("takes target names from " + list + ", not \"" + targetText + "\"");
                return false;
            }
            if (!seenTargets.insert(targetText).second)
            {
                bad("repeated target \"" + targetText + "\"");
                return false;
            }
            return true;
        };
        if (!k_CheckTarget(*a.m_Text))
        {
            return;
        }
        for (const auto& more : a.m_MoreTexts)
        {
            if (!k_CheckTarget(more))
            {
                return;
            }
        }
        break;
    }
    case Annotations::Argument::TagList:
    {
        if (!a.m_Text)
        {
            bad("takes tag names as texts: `@test::tag(\"slow\")`");
            return;
        }
        std::set<std::string> seenTags;
        const auto k_CheckTag = [&](const std::string& tagText)
        {
            if (tagText.empty() || tagText.size() > 64)
            {
                bad("takes tag names of 1-64 ASCII characters (`a-z`, `A-Z`, `0-9`, "
                    "`_`, `.`, "
                    "`-`)");
                return false;
            }
            for (const char k_RawCh : tagText)
            {
                const auto k_Ch = static_cast<unsigned char>(k_RawCh);
                const bool k_OkCh = (k_Ch >= 'a' && k_Ch <= 'z') || (k_Ch >= 'A' && k_Ch <= 'Z') ||
                                    (k_Ch >= '0' && k_Ch <= '9') || k_Ch == '_' || k_Ch == '.' || k_Ch == '-';
                if (!k_OkCh)
                {
                    bad("invalid tag \"" + tagText + "\": use ASCII `a-z`, `A-Z`, `0-9`, `_`, `.`, `-`");
                    return false;
                }
            }
            if (!seenTags.insert(tagText).second)
            {
                bad("repeated tag \"" + tagText + "\"");
                return false;
            }
            return true;
        };
        if (!k_CheckTag(*a.m_Text))
        {
            return;
        }
        for (const auto& more : a.m_MoreTexts)
        {
            if (!k_CheckTag(more))
            {
                return;
            }
        }
        break;
    }
    }
    m_Builtins.push_back(std::move(a));
}

void Parser::ParseUserAnnotation(const Token& start, const Token& first)
{
    if (!At("::"))
    {
        Fail("E0801", "user annotations must be qualified (`@module::Name`), not '@" + first.m_Text + "'",
             {start.m_Span.m_Start, first.m_Span.m_End});
        return;
    }
    UserAnnotation ua;
    ua.m_Path = first.m_Text;
    ua.m_SegmentSpans.push_back(first.m_Span);
    size_t segments = 1;
    while (At("::"))
    {
        Take();
        const auto k_Seg = ParseIdentifier();
        if (m_Stopped)
        {
            return;
        }
        ua.m_Path += '.' + k_Seg.m_Text;
        ua.m_SegmentSpans.push_back(k_Seg.m_Span);
        ++segments;
    }
    ua.m_PathSpan = {first.m_Span.m_Start, ua.m_SegmentSpans.back().m_End};
    if (At("("))
    {
        Fail("E0802",
             "user annotation values use struct initializer syntax `@" + ua.m_Path +
                 " { field: value }`, not positional `(...)`",
             Peek().m_Span);
        return;
    }
    std::shared_ptr<Expr> init;
    {
        const AstArenaPauseGuard k_Pause;
        init = std::make_shared<Expr>();
        init->m_Kind = Expr::Kind::Initializer;
        init->m_Text = ua.m_Path;
        init->m_ModuleSegments = segments - 1;
        init->m_Span = {start.m_Span.m_Start, ua.m_PathSpan.m_End};
        if (Eat("{"))
        {
            ParseInitializer(*init);
            if (m_Stopped)
            {
                return;
            }
            ua.m_Span = {start.m_Span.m_Start, init->m_Span.m_End};
        }
        else
        {
            init->m_RestDefaults = true;
            ua.m_Span = {start.m_Span.m_Start, ua.m_PathSpan.m_End};
        }
    }
    ua.m_Init = std::move(init);
    m_UserAnnotations.push_back(std::move(ua));
}

void Parser::AttachBuiltins(std::vector<BuiltinAnnotation>& into, unsigned target)
{
    if (m_Stopped)
    {
        return;
    }
    for (const auto& a : m_Builtins)
    {
        const auto* entry = Annotations::Find(a.m_Space, a.m_Name);
        if ((entry->m_Targets & target) == 0)
        {
            Fail("E0801", DirectiveName(a) + " attaches to " + std::string(entry->m_Attaches), a.m_Span);
            return;
        }
    }
    // D695: a valid directive whose engine has not landed is refused, never
    // ignored.
    for (const auto& a : m_Builtins)
    {
        const auto* entry = Annotations::Find(a.m_Space, a.m_Name);
        if ((entry->m_Effective & target) == 0)
        {
            Fail("E0901", "'" + DirectiveName(a) + "' parsed but has no layout effect yet", a.m_Span);
            return;
        }
        if (a.m_Space == "layout" && a.m_Name == "gpu" && a.m_Text && *a.m_Text == "hlsl_cbuffer")
        {
            Fail("E0901",
                 "'@layout::gpu(\"hlsl_cbuffer\")' parsed but has no layout effect "
                 "yet",
                 a.m_Span);
            return;
        }
    }
    into = std::move(m_Builtins);
    m_Builtins.clear();
}

void Parser::RefuseUnattached()
{
    if (m_Stopped)
    {
        return;
    }
    if (!m_Builtins.empty())
    {
        const auto& a = m_Builtins.front();
        Fail("E0801",
             DirectiveName(a) + " does not attach to this declaration; it attaches to " +
                 std::string(Annotations::Find(a.m_Space, a.m_Name)->m_Attaches),
             a.m_Span);
        return;
    }
    if (!m_UserAnnotations.empty())
    {
        const auto& ua = m_UserAnnotations.front();
        Fail("E0801",
             "user annotation '@" + ua.m_Path +
                 "' does not attach to this declaration; user annotations attach "
                 "to struct, "
                 "enum, field, variant, or fn declarations",
             ua.m_Span);
    }
}

auto Parser::UserAnnotationAttachable() const -> bool
{
    size_t atToken = m_Position;
    if (atToken < m_Tokens.size() && m_Tokens[atToken].m_Text == "pub")
    {
        ++atToken;
        if (atToken + 2 < m_Tokens.size() && m_Tokens[atToken].m_Text == "(" &&
            (m_Tokens[atToken + 1].m_Text == "pkg" || m_Tokens[atToken + 1].m_Text == "std") &&
            m_Tokens[atToken + 2].m_Text == ")")
        {
            atToken += 3;
        }
    }
    if (atToken >= m_Tokens.size())
    {
        return false;
    }
    if ((m_Tokens[atToken].m_Text == "extern" || m_Tokens[atToken].m_Text == "export") &&
        atToken + 2 < m_Tokens.size() && Agni::ParseAbi(m_Tokens[atToken + 1].m_Text) &&
        (m_Tokens[atToken + 2].m_Text == "fn" ||
         (m_Tokens[atToken + 2].m_Text == "unsafe" && atToken + 3 < m_Tokens.size() &&
          m_Tokens[atToken + 3].m_Text == "fn")))
    {
        return true;
    }
    // `[reflect] [linear] [ref] [c] struct` or `[linear] [ref] enum`
    size_t sTok = atToken;
    if (sTok < m_Tokens.size() && m_Tokens[sTok].m_Text == "reflect")
    {
        ++sTok;
    }
    if (sTok < m_Tokens.size() && m_Tokens[sTok].m_Text == "linear")
    {
        ++sTok;
    }
    if (sTok < m_Tokens.size() && m_Tokens[sTok].m_Text == "ref")
    {
        ++sTok;
    }
    if (sTok < m_Tokens.size() && m_Tokens[sTok].m_Text == "c" && sTok + 1 < m_Tokens.size() &&
        m_Tokens[sTok + 1].m_Text == "struct")
    {
        ++sTok;
    }
    if (sTok < m_Tokens.size() && (m_Tokens[sTok].m_Text == "struct" || m_Tokens[sTok].m_Text == "enum"))
    {
        return true;
    }
    // `[const] [async|gen] [unsafe] fn`
    size_t fTok = atToken;
    if (fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "const")
    {
        ++fTok;
    }
    if (fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "async")
    {
        ++fTok;
        if (fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "gen")
        {
            ++fTok;
        }
    }
    else if (fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "gen")
    {
        ++fTok;
    }
    if (fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "unsafe")
    {
        ++fTok;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && fTok < m_Tokens.size() &&
        (m_Tokens[fTok].m_Text == "mut" || m_Tokens[fTok].m_Text == "move"))
    {
        ++fTok;
    }
    return fTok < m_Tokens.size() && m_Tokens[fTok].m_Text == "fn";
}

auto Parser::DirectiveAttachable() const -> bool
{
    if (!m_Builtins.empty() && std::ranges::all_of(m_Builtins,
                                                   [](const auto& a)
                                                   {
                                                       return a.m_Space == "lint" && a.m_Name == "deprecated";
                                                   }))
    {
        if (UserAnnotationAttachable())
        {
            return true;
        }
        size_t atToken = m_Position;
        if (atToken < m_Tokens.size() && m_Tokens[atToken].m_Text == "pub")
        {
            ++atToken;
            if (atToken + 2 < m_Tokens.size() && m_Tokens[atToken].m_Text == "(" &&
                (m_Tokens[atToken + 1].m_Text == "pkg" || m_Tokens[atToken + 1].m_Text == "std") &&
                m_Tokens[atToken + 2].m_Text == ")")
            {
                atToken += 3;
            }
        }
        if (atToken >= m_Tokens.size())
        {
            return false;
        }
        if ((m_Tokens[atToken].m_Text == "extern" || m_Tokens[atToken].m_Text == "export") &&
            atToken + 2 < m_Tokens.size() && Agni::ParseAbi(m_Tokens[atToken + 1].m_Text) &&
            (m_Tokens[atToken + 2].m_Text == "let" || m_Tokens[atToken + 2].m_Text == "var" ||
             m_Tokens[atToken + 2].m_Text == "fn" || m_Tokens[atToken + 2].m_Text == "unsafe"))
        {
            return true;
        }
        const auto& word = m_Tokens[atToken].m_Text;
        const bool k_CDecl = word == "c" && atToken + 1 < m_Tokens.size() &&
                             (m_Tokens[atToken + 1].m_Text == "struct" || m_Tokens[atToken + 1].m_Text == "union" ||
                              m_Tokens[atToken + 1].m_Text == "enum" || m_Tokens[atToken + 1].m_Text == "opaque");
        const bool k_UnsafeIface =
            word == "unsafe" && atToken + 1 < m_Tokens.size() && m_Tokens[atToken + 1].m_Text == "interface";
        return word == "const" || word == "type" || word == "distinct" || word == "interface" || word == "static" ||
               word == "thread_local" || word == "let" || word == "var" || k_CDecl || k_UnsafeIface;
    }
    if (std::ranges::any_of(m_Builtins,
                            [](const auto& a)
                            {
                                return a.m_Space == "task" || a.m_Space == "codegen";
                            }))
    {
        // Includes `pub(pkg) fn` / `async fn` / `const fn`. Function parsers
        // validate details.
        return UserAnnotationAttachable();
    }
    size_t atToken = m_Position;
    if (atToken < m_Tokens.size() && m_Tokens[atToken].m_Text == "pub")
    {
        ++atToken;
    }
    // L-7 slice 2: `@layout::..` on a `reflect struct` / `reflect c struct`
    // (dylib tables).
    if (atToken + 1 < m_Tokens.size() && m_Tokens[atToken].m_Text == "reflect" &&
        (m_Tokens[atToken + 1].m_Text == "struct" || m_Tokens[atToken + 1].m_Text == "c"))
    {
        ++atToken;
    }
    if (atToken >= m_Tokens.size())
    {
        return false;
    }
    // R6a.7 slice 4: `extern C let / var` takes `@link::dllimport`; R6a.8:
    // `extern` / `export C fn` and `extern C let / var` take `@link::name`.
    if ((m_Tokens[atToken].m_Text == "extern" || m_Tokens[atToken].m_Text == "export") &&
        atToken + 2 < m_Tokens.size() && Agni::ParseAbi(m_Tokens[atToken + 1].m_Text) &&
        (m_Tokens[atToken + 2].m_Text == "let" || m_Tokens[atToken + 2].m_Text == "var" ||
         m_Tokens[atToken + 2].m_Text == "fn" || m_Tokens[atToken + 2].m_Text == "unsafe"))
    {
        return true;
    }
    const auto& word = m_Tokens[atToken].m_Text;
    const bool k_CRecord = word == "c" && atToken + 1 < m_Tokens.size() &&
                           (m_Tokens[atToken + 1].m_Text == "struct" || m_Tokens[atToken + 1].m_Text == "union");
    // D780: `[pub] ref struct` takes `@runtime::lang_item`.
    const bool k_RefRecord = word == "ref" && atToken + 1 < m_Tokens.size() && m_Tokens[atToken + 1].m_Text == "struct";
    // LC5: `[pub] unsafe interface` (`Region`, `StableList`) takes
    // `@runtime::lang_item`.
    const bool k_UnsafeIface =
        word == "unsafe" && atToken + 1 < m_Tokens.size() && m_Tokens[atToken + 1].m_Text == "interface";
    // SA.6 slice 3: `[pub] [pub(pkg|std)] [const] [async|gen] [unsafe] [mut|move] fn`
    // takes `@runtime::builtin` / `@runtime::lang_item`.
    if (UserAnnotationAttachable())
    {
        return true;
    }
    const bool k_Function =
        word == "fn" || (word == "unsafe" && atToken + 1 < m_Tokens.size() && m_Tokens[atToken + 1].m_Text == "fn");
    if (atToken == m_Position && m_Tokens[atToken].m_Text == "test" && atToken + 1 < m_Tokens.size() &&
        m_Tokens[atToken + 1].m_Kind == Token::Kind::Text && !m_Tokens[atToken + 1].m_Text.empty() &&
        m_Tokens[atToken + 1].m_Text.front() == '"')
    {
        return true;
    }
    // H4.3: `[pub] static NAME: T = init;` takes the Static directives.
    return word == "struct" || word == "enum" || word == "interface" || word == "let" || word == "var" ||
           word == "static" || word == "thread_local" || k_CRecord || k_RefRecord || k_UnsafeIface || k_Function;
}

auto Parser::ParseFieldBuiltins(bool gpuRecord, bool cRecord, bool allowUser, std::vector<UserAnnotation>* fieldUsers)
    -> std::vector<BuiltinAnnotation>
{
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return {};
    }
    if (!conditions.empty())
    {
        Fail("E0122", "target annotations attach to top-level imports and declarations", conditions.front().m_Span);
        return {};
    }
    std::vector<BuiltinAnnotation> result;
    AttachBuiltins(result, Annotations::Target::k_Field | (gpuRecord ? Annotations::Target::k_GpuField : 0U) |
                               (cRecord ? Annotations::Target::k_CField : 0U));
    if (m_Stopped)
    {
        return {};
    }
    if (fieldUsers && allowUser)
    {
        AttachUserAnnotations(*fieldUsers);
    }
    else
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return {};
        }
    }
    return result;
}

auto Parser::ParseVariantFieldAnnotations() -> std::vector<UserAnnotation>
{
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return {};
    }
    if (!conditions.empty())
    {
        Fail("E0122", "target annotations attach to top-level imports and declarations", conditions.front().m_Span);
        return {};
    }
    if (!m_Builtins.empty())
    {
        RefuseUnattached();
        if (m_Stopped)
        {
            return {};
        }
    }
    std::vector<UserAnnotation> result;
    AttachUserAnnotations(result);
    return result;
}

auto Parser::ParseClosureInlineHint(size_t& spanStart) -> std::optional<std::string>
{
    spanStart = Peek().m_Span.m_Start;
    auto savedBuiltins = std::move(m_Builtins);
    auto savedUsers = std::move(m_UserAnnotations);
    m_Builtins.clear();
    m_UserAnnotations.clear();
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        m_Builtins = std::move(savedBuiltins);
        m_UserAnnotations = std::move(savedUsers);
        return std::nullopt;
    }
    if (!conditions.empty())
    {
        m_Builtins = std::move(savedBuiltins);
        m_UserAnnotations = std::move(savedUsers);
        Fail("E0122", "target annotations attach to top-level imports and declarations", conditions.front().m_Span);
        return std::nullopt;
    }
    if (!m_UserAnnotations.empty())
    {
        const auto k_Span = m_UserAnnotations.front().m_Span;
        const auto k_Path = m_UserAnnotations.front().m_Path;
        m_Builtins = std::move(savedBuiltins);
        m_UserAnnotations = std::move(savedUsers);
        Fail("E0801",
             "user annotation '@" + k_Path +
                 "' does not attach to closure expressions; only @codegen::inline and @codegen::noinline do",
             k_Span);
        return std::nullopt;
    }
    std::vector<BuiltinAnnotation> attached;
    AttachBuiltins(attached, Annotations::Target::k_Closure);
    m_Builtins = std::move(savedBuiltins);
    m_UserAnnotations = std::move(savedUsers);
    if (m_Stopped)
    {
        return std::nullopt;
    }
    std::string hint;
    for (const auto& a : attached)
    {
        if (a.m_Space == "codegen" && (a.m_Name == "inline" || a.m_Name == "noinline"))
        {
            if (!hint.empty() && hint != a.m_Name)
            {
                Fail("E0803", "choose either @codegen::inline or @codegen::noinline", a.m_Span);
                return std::nullopt;
            }
            hint = a.m_Name;
        }
    }
    return hint;
}

auto Parser::ParseTargetAnnotations() -> std::vector<TargetPredicate>
{
    std::vector<TargetPredicate> result;
    if (m_Stopped)
    {
        return result;
    }
    while (At("@"))
    {
        if (IsAtImportCAt(m_Position))
        {
            break;
        }
        Take();
        const auto k_Start = m_Tokens[m_Position - 1];
        Mark(k_Start, SyntaxLayout::Role::Prefix);
        const auto k_Space = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        if (k_Space.m_Text == "deprecated" && !At("::"))
        {
            ParseBuiltinAnnotation(k_Start, k_Space, true);
            if (m_Stopped)
            {
                return {};
            }
            continue;
        }
        // H5.3b: `@build::feature("x")` / `@build::profile("x")` / `@build::test`
        // are conditions; other `@build::` directives stay built-in annotations.
        const bool k_BuildCondition =
            k_Space.m_Text == "build" && At("::") && m_Position + 1 < m_Tokens.size() &&
            (m_Tokens[m_Position + 1].m_Text == "feature" || m_Tokens[m_Position + 1].m_Text == "profile" ||
             m_Tokens[m_Position + 1].m_Text == "test");
        if (k_Space.m_Text != "target" && !k_BuildCondition)
        {
            // Reserve only these spellings. A user module named task/lint may still
            // define annotations with other names.
            if (Annotations::ReservedNamespace(k_Space.m_Text) ||
                ((k_Space.m_Text == "task" || k_Space.m_Text == "lint") && At("::") &&
                 m_Position + 1 < m_Tokens.size() &&
                 (m_Position + 2 >= m_Tokens.size() || m_Tokens[m_Position + 2].m_Text != "::") &&
                 Annotations::Find(k_Space.m_Text, m_Tokens[m_Position + 1].m_Text)))
            {
                ParseBuiltinAnnotation(k_Start, k_Space);
            }
            else
            {
                ParseUserAnnotation(k_Start, k_Space);
            }
            if (m_Stopped)
            {
                return {};
            }
            continue;
        }
        Need("::");
        if (m_Stopped)
        {
            return {};
        }
        if (k_BuildCondition)
        {
            const auto k_Name = Take();
            result.push_back(ConditionLeaf(k_Start, "build::" + k_Name.m_Text));
        }
        else
        {
            result.push_back(ConditionTerm(k_Start));
        }
        if (m_Stopped)
        {
            return {};
        }
    }
    return result;
}

auto Parser::ConditionTerm(const Token& start) -> TargetPredicate
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return {};
    }
    auto name = ParseIdentifier();
    if (m_Stopped)
    {
        return {};
    }
    std::string predicate = name.m_Text;
    if (predicate == "build" && At("::"))
    {
        Need("::");
        predicate += "::" + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return {};
        }
    }
    if (predicate != "any" && predicate != "all" && predicate != "not")
    {
        return ConditionLeaf(start, predicate, name.m_Span);
    }
    TargetPredicate node;
    node.m_Kind = predicate == "any"   ? TargetPredicate::Kind::Any
                  : predicate == "all" ? TargetPredicate::Kind::All
                                       : TargetPredicate::Kind::Not;
    node.m_Predicate = predicate;
    const auto k_Lparen = Need("(");
    if (m_Stopped)
    {
        return {};
    }
    Mark(k_Lparen, SyntaxLayout::Role::Tight);
    if (!At(")"))
    {
        do
        {
            node.m_Children.push_back(ConditionTerm(Peek()));
            if (m_Stopped)
            {
                return {};
            }
        } while (Eat(","));
    }
    const auto k_End = Need(")");
    if (m_Stopped)
    {
        return {};
    }
    node.m_Span = {start.m_Span.m_Start, k_End.m_Span.m_End};
    if (node.m_Children.empty() || (node.m_Kind == TargetPredicate::Kind::Not && node.m_Children.size() != 1))
    {
        Fail("E0122",
             node.m_Kind == TargetPredicate::Kind::Not ? "@target::not takes exactly one condition"
                                                       : "@target::" + predicate + " takes at least one condition",
             node.m_Span);
        return {};
    }
    return node;
}

auto Parser::ConditionLeaf(const Token& start, const std::string& predicate, std::optional<Span> nameSpan)
    -> TargetPredicate
{
    if (!ConditionPredicate(predicate))
    {
        Fail("E0120", "unknown built-in target predicate '" + predicate + "'", nameSpan.value_or(start.m_Span));
        return {};
    }
    if (predicate == "build::test")
    {
        if (At("("))
        {
            Fail("E0122", "@build::test does not take arguments", Peek().m_Span);
            return {};
        }
        return {predicate, "", {start.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End}};
    }
    const auto k_Lparen = Need("(");
    if (m_Stopped)
    {
        return {};
    }
    Mark(k_Lparen, SyntaxLayout::Role::Tight);
    if (Peek().m_Kind != Token::Kind::Text)
    {
        Fail("E0122", "target predicates require one compile-time string literal", Peek().m_Span);
        return {};
    }
    const auto k_Argument = Take();
    std::string value;
    if (!TryDecodeText(m_Source, k_Argument, value))
    {
        m_Stopped = true;
        return {};
    }
    auto end = Need(")");
    if (m_Stopped)
    {
        return {};
    }
    if (!TargetPredicateValue(predicate, value))
    {
        Fail("E0121",
             "invalid value '" + value + "' for " + (predicate.starts_with("build::") ? "@" : "@target::") + predicate,
             k_Argument.m_Span);
        return {};
    }
    return {predicate, std::move(value), {start.m_Span.m_Start, end.m_Span.m_End}};
}

} // namespace Agni::SyntaxInternal
