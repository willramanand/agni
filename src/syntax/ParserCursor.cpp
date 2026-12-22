#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::OwnerParams(const std::string& owner) -> const std::vector<std::string>*
{
    if (!m_OwnerGenericNames)
    {
        m_OwnerGenericNames.emplace();
        for (size_t i = 0; i + 2 < m_Tokens.size(); ++i)
        {
            if ((m_Tokens[i].m_Text != "struct" && m_Tokens[i].m_Text != "enum") ||
                m_Tokens[i + 1].m_Kind != Token::Kind::Word || m_Tokens[i + 2].m_Text != "<")
            {
                continue;
            }
            auto& genericNames = (*m_OwnerGenericNames)[m_Tokens[i + 1].m_Text];
            int angleDepth = 1;
            bool expect = true;
            for (size_t j = i + 3; j < m_Tokens.size() && angleDepth > 0; ++j)
            {
                const auto& t = m_Tokens[j].m_Text;
                if (t == "{" || t == ";")
                {
                    break;
                }
                if (t == "<")
                {
                    ++angleDepth;
                }
                else if (t == ">")
                {
                    --angleDepth;
                }
                else if (t == ">>")
                {
                    angleDepth -= 2;
                }
                else if (angleDepth == 1 && t == ",")
                {
                    expect = true;
                }
                else if (angleDepth == 1 && expect && m_Tokens[j].m_Kind == Token::Kind::Word &&
                         !((t == "linear" || t == "ref" || t == "const") && j + 1 < m_Tokens.size() &&
                           m_Tokens[j + 1].m_Kind == Token::Kind::Word))
                {
                    genericNames.push_back(t);
                    expect = false;
                }
            }
        }
    }
    const auto k_Found = m_OwnerGenericNames->find(owner);
    return k_Found == m_OwnerGenericNames->end() ? nullptr : &k_Found->second;
}

void Parser::DropEmbeds(size_t origin)
{
    const size_t k_From = origin < m_Tokens.size() ? m_Tokens[origin].m_Span.m_Start : SIZE_MAX;
    while (!m_Embeds.empty() && m_Embeds.back().m_Start >= k_From)
    {
        m_Embeds.pop_back();
    }
    // H5.4: the gated arms / blocks of the discarded nodes (SelectTarget would
    // touch freed Stmt / Expr).
    std::erase_if(m_ConditionBlocks,
                  [&](const auto& site)
                  {
                      return site.m_Start >= k_From;
                  });
}

auto Parser::ParseEmbedding(const Token& atSign) -> E
{
    Mark(atSign, SyntaxLayout::Role::Prefix);
    ParseIdentifier(); // `build` (expr() checked it)
    Need("::");
    const auto k_Name = ParseIdentifier();
    if (m_Stopped)
    {
        return {};
    }
    if (k_Name.m_Text != "embed" && k_Name.m_Text != "embed_text" && k_Name.m_Text != "embed_dir")
    {
        Fail("E0801",
             "unknown built-in '@build::" + k_Name.m_Text +
                 "' in an expression (only @build::embed / @build::embed_text / "
                 "@build::embed_dir)",
             {atSign.m_Span.m_Start, k_Name.m_Span.m_End});
        return {};
    }
    const std::string k_Spelled = "@build::" + k_Name.m_Text;
    const auto k_Lparen = Need("(");
    if (m_Stopped)
    {
        return {};
    }
    Mark(k_Lparen, SyntaxLayout::Role::Tight);
    if (Peek().m_Kind != Token::Kind::Text || Peek().m_Text.front() == '$')
    {
        Fail("E0802", k_Spelled + " takes one string literal path", Peek().m_Span);
        return {};
    }
    const auto k_Path = Take();
    if (At(","))
    {
        Fail("E0901", k_Spelled + " does not support options such as `align = N`", Peek().m_Span);
        return {};
    }
    Need(")");
    if (m_Stopped)
    {
        return {};
    }
    auto e = MakeExpr();
    e->m_Kind = Expr::Kind::Integer;
    if (k_Name.m_Text == "embed_dir")
    {
        e->m_Literal = Expr::Literal::DirEntries;
        m_TextLiterals = true;
    }
    else if (k_Name.m_Text == "embed")
    {
        e->m_Literal = Expr::Literal::Bytes;
    }
    else
    {
        e->m_Literal = Expr::Literal::Text;
        m_TextLiterals = true;
    }
    if (!TryDecodeText(m_Source, k_Path, e->m_Text))
    {
        m_Stopped = true;
        return {};
    }
    e->m_EmbedPending = true;
    m_Embeds.push_back({e.Get(), atSign.m_Span.m_Start});
    return e;
}

auto Parser::SaveBodyMark() const -> Parser::BodyMark
{
    return {m_Position,
            m_Closures.size(),
            m_ClosureCount,
            m_HiddenLoops,
            m_HiddenDestructures,
            m_Embeds.size(),
            m_ConditionBlocks.size(),
            m_Resyncs,
            m_Source.m_Diagnostics.size(),
            m_Source.m_Warnings.size(),
            {m_RangeValueUsed, m_InclusiveRangeUsed, m_TextLiterals, m_CTextLiterals, m_LayoutQueryUsed}};
}

void Parser::RestoreBodyMark(const BodyMark& mark)
{
    m_Position = mark.m_Pos;
    m_Closures.resize(mark.m_Closures);
    m_ClosureCount = mark.m_ClosureCount;
    m_HiddenLoops = mark.m_HiddenLoops;
    m_HiddenDestructures = mark.m_HiddenDestructures;
    m_Embeds.resize(mark.m_Embeds);
    m_ConditionBlocks.resize(mark.m_Conditions);
    m_Resyncs = mark.m_Resyncs;
    m_Source.m_Diagnostics.resize(mark.m_Diagnostics);
    m_Source.m_Warnings.resize(mark.m_Warnings);
    m_RangeValueUsed = mark.m_Flags[0];
    m_InclusiveRangeUsed = mark.m_Flags[1];
    m_TextLiterals = mark.m_Flags[2];
    m_CTextLiterals = mark.m_Flags[3];
    m_LayoutQueryUsed = mark.m_Flags[4];
}

auto Parser::BodyUnchanged(const BodyMark& mark) const -> bool
{
    const BodyMark k_Now = SaveBodyMark();
    if (k_Now.m_Closures != mark.m_Closures || k_Now.m_ClosureCount != mark.m_ClosureCount ||
        k_Now.m_HiddenLoops != mark.m_HiddenLoops || k_Now.m_HiddenDestructures != mark.m_HiddenDestructures ||
        k_Now.m_Embeds != mark.m_Embeds || k_Now.m_Conditions != mark.m_Conditions ||
        k_Now.m_Resyncs != mark.m_Resyncs || k_Now.m_Diagnostics != mark.m_Diagnostics ||
        k_Now.m_Warnings != mark.m_Warnings ||
        !std::equal(std::begin(k_Now.m_Flags), std::end(k_Now.m_Flags), std::begin(mark.m_Flags)))
    {
        return false;
    }
    // module(): the `StringView` / `CStr` / `WStr` imports scan every token;
    // owner_params() scans `struct` / `enum` heads.
    for (size_t k = mark.m_Pos; k < k_Now.m_Pos && k < m_Tokens.size(); ++k)
    {
        const auto& t = m_Tokens[k];
        if (t.m_Kind == Token::Kind::Word && (t.m_Text == "StringView" || t.m_Text == "CStr" || t.m_Text == "WStr" ||
                                              t.m_Text == "struct" || t.m_Text == "enum"))
        {
            return false;
        }
    }
    return true;
}

auto Parser::PortableSignature(const Function& f) -> bool
{
    return f.m_Name.find('.') == std::string::npos && f.m_Name != "main" && f.m_DestructorTarget.empty() &&
           !f.m_ConformanceStatement && !f.m_Receiver && !f.m_MethodType && f.m_Generics.empty() &&
           f.m_OwnerGenerics == 0 && !f.m_ConstFn && !f.m_AsyncFunction && !f.m_Closure && !f.m_Test && !f.m_Bench &&
           f.m_CAbi == Function::CAbi::None && !f.m_Builtin;
}

auto Parser::DeclOnlySkippable(const Function& f) const -> bool
{
    return m_DeclOnlyBodies && m_TypeParameterNames.empty() && f.m_Generics.empty() && f.m_OwnerGenerics == 0 &&
           f.m_OwnerBounds.empty() && !f.m_ConstFn && !f.m_AsyncFunction && !f.m_Closure && !f.m_Test && !f.m_Bench &&
           f.m_CAbi == Function::CAbi::None && !f.m_Builtin && f.m_DestructorTarget.empty() &&
           !f.m_ConformanceStatement && !f.m_MethodType && f.m_Name != "main";
}

auto Parser::BodyModuleSideEffectsClear(const BodyMark& mark) const -> bool
{
    const BodyMark k_Now = SaveBodyMark();
    return k_Now.m_Closures == mark.m_Closures && k_Now.m_ClosureCount == mark.m_ClosureCount &&
           k_Now.m_Embeds == mark.m_Embeds && k_Now.m_Conditions == mark.m_Conditions &&
           k_Now.m_Resyncs == mark.m_Resyncs && k_Now.m_Diagnostics == mark.m_Diagnostics &&
           k_Now.m_Warnings == mark.m_Warnings &&
           std::equal(std::begin(k_Now.m_Flags), std::end(k_Now.m_Flags), std::begin(mark.m_Flags));
}

auto Parser::TrySkipDeclOnlyBody(Function& f) -> bool
{
    if (!At("{"))
    {
        return false;
    }
    const size_t k_SavedPos = m_Position;
    const bool k_SavedLayout = m_LayoutQueryUsed;
    const bool k_SavedText = m_TextLiterals;
    const bool k_SavedCtext = m_CTextLiterals;
    const auto k_Restore = [&]()
    {
        m_Position = k_SavedPos;
        m_LayoutQueryUsed = k_SavedLayout;
        m_TextLiterals = k_SavedText;
        m_CTextLiterals = k_SavedCtext;
    };
    const Token k_Lbrace = Take();
    Token rbrace = k_Lbrace;
    size_t braceDepth = 1;
    while (braceDepth > 0 && Peek().m_Kind != Token::Kind::End)
    {
        const Token k_T = Take();
        if (k_T.m_Kind == Token::Kind::Symbol)
        {
            if (k_T.m_Text == "{")
            {
                ++braceDepth;
            }
            else if (k_T.m_Text == "}")
            {
                --braceDepth;
                if (braceDepth == 0)
                {
                    rbrace = k_T;
                }
            }
            else if (k_T.m_Text == ".." || k_T.m_Text == "..=" ||
                     (k_T.m_Text == "@" && Peek().m_Kind == Token::Kind::Word &&
                      (Peek().m_Text == "build" || Peek().m_Text == "target")))
            {
                // Range syntax may represent slice slicing, for-headers, or value
                // Range;
                // `@build`/`@target` also need full block parsing to preserve exact
                // imports.
                k_Restore();
                return false;
            }
        }
        else if (k_T.m_Kind == Token::Kind::Word)
        {
            if (k_T.m_Text == "fn" && Peek().m_Kind == Token::Kind::Symbol &&
                (Peek().m_Text == "(" || Peek().m_Text == "[" || Peek().m_Text == "<"))
            {
                // Closures lift $closureN functions into Module::functions.
                k_Restore();
                return false;
            }
            if (k_T.m_Text == "size_of" || k_T.m_Text == "align_of" || k_T.m_Text == "offset_of")
            {
                m_LayoutQueryUsed = true;
            }
        }
        else if (k_T.m_Kind == Token::Kind::Text)
        {
            if (!k_T.m_Text.empty() && k_T.m_Text.front() == '$')
            {
                // Interpolated $"..." holes can contain arbitrary expressions/closures.
                k_Restore();
                return false;
            }
            if (!k_T.m_Text.empty() && (k_T.m_Text.front() == 'c' || k_T.m_Text.front() == 'w'))
            {
                m_CTextLiterals = true;
            }
            else if (k_T.m_Text.empty() || k_T.m_Text.front() != 'b')
            {
                m_TextLiterals = true;
            }
        }
    }
    if (braceDepth != 0)
    {
        k_Restore();
        return false;
    }
    auto empty = MakeStmt();
    empty->m_Kind = Stmt::Kind::Block;
    empty->m_Span = {k_Lbrace.m_Span.m_Start, rbrace.m_Span.m_End};
    f.m_Body = std::move(empty);
    f.m_LazyBody = f.m_Body->m_Span;
    f.m_BodyPortable = false;
    return true;
}

auto Parser::RawAddressFollows() const -> bool
{
    if (m_TypeRemainder || !At("raw") || m_Position + 1 >= m_Tokens.size())
    {
        return false;
    }
    static const std::set<std::string, std::less<>> k_OperandKeywords = {"mut", "true",  "false", "null", "move",
                                                                         "new", "match", "try",   "await"};
    const auto& next = m_Tokens[m_Position + 1];
    return (next.m_Kind == Token::Kind::Word &&
            (!ReservedWord(next.m_Text) || k_OperandKeywords.contains(next.m_Text))) ||
           next.m_Kind == Token::Kind::Number || next.m_Kind == Token::Kind::Char || next.m_Kind == Token::Kind::Text ||
           next.m_Text == "*" ||
           // H2.2c (D661): `&raw (*p).f` is a raw address; a call of a fn named
           // `raw` is borrowed as `&(raw(..))`.
           next.m_Text == "(";
}

auto Parser::ParseVisibility(std::optional<Span>* stdOnly, bool* package) -> bool
{
    if (m_Stopped)
    {
        return false;
    }
    if (At("public") && m_Position + 1 < m_Tokens.size())
    {
        const auto& nxt = m_Tokens[m_Position + 1].m_Text;
        const bool k_FieldDecl = package && !stdOnly && m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word &&
                                 m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 2].m_Text == ":";
        if (k_FieldDecl || nxt == "fn" || nxt == "struct" || nxt == "enum" || nxt == "const" || nxt == "type" ||
            nxt == "static" || nxt == "interface" || nxt == "distinct" || nxt == "inline" || nxt == "noinline" ||
            nxt == "unsafe" || nxt == "async" || nxt == "gen" || nxt == "c" || nxt == "reflect" || nxt == "ref" ||
            nxt == "linear" || nxt == "extern" || nxt == "export" || nxt == "@")
        {
            auto d = DiagnosticRules::Error(m_Source, DiagnosticRules::k_VisibilityPublicKeyword, Peek().m_Span,
                                            "use 'pub' to expose a declaration", "declare-visibility",
                                            "Replace `public` with `pub`.");
            d.m_Fix = "pub";
            Fail(std::move(d));
            return false;
        }
    }
    const auto k_Start = Peek().m_Span;
    if (!Eat("pub"))
    {
        return false;
    }
    // D1106: `pub(pkg)` = public to the modules of the defining package (items,
    // methods, fields).
    if (At("(") && m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "pkg" &&
        m_Tokens[m_Position + 2].m_Text == ")")
    {
        if (!package)
        {
            Fail("E0003", "pub(pkg) applies to declarations and struct fields only", k_Start);
            return false;
        }
        Mark(Take(), SyntaxLayout::Role::Tight);
        Take();
        const auto k_End = Take().m_Span.m_End;
        if (package)
        {
            *package = true;
        }
        if (stdOnly)
        {
            *stdOnly = Span{k_Start.m_Start, k_End};
        }
        return true;
    }
    // L7.12: `pub(std)` has been consolidated into `pub(pkg)`.
    if (At("(") && m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "std" &&
        m_Tokens[m_Position + 2].m_Text == ")")
    {
        const auto k_End = m_Tokens[m_Position + 2].m_Span.m_End;
        auto d = DiagnosticRules::Error(m_Source, DiagnosticRules::k_VisibilityPubStd, {k_Start.m_Start, k_End},
                                        "`pub(std)` has been consolidated into `pub(pkg)`", "declare-visibility",
                                        "Replace `pub(std)` with `pub(pkg)`.");
        d.m_Fix = "pub(pkg)";
        Fail(std::move(d));
        return false;
    }
    return true;
}

auto Parser::CanRecover() -> bool
{
    if (m_Source.m_Diagnostics.empty())
    {
        return false;
    }
    const auto& code = m_Source.m_Diagnostics.back().m_Code;
    if (code != "E0003" && code != "E0004" && code != "E0106")
    {
        return false;
    }
    if (const size_t k_Limit = ErrorLimit(); k_Limit != 0 && m_Source.m_Diagnostics.size() >= k_Limit)
    {
        Fail("E0002", ErrorLimitNote(k_Limit), Peek().m_Span);
        return false;
    }
    return true;
}

auto Parser::RecoverMember(size_t open, size_t memberStart) -> Parser::Recovery
{
    DropEmbeds(memberStart);
    if (!CanRecover())
    {
        return Recovery::Propagate;
    }
    int braceDepth = 0; // braces open inside the member at the error point
    for (size_t i = open + 1; i < m_Position; ++i)
    {
        braceDepth += m_Tokens[i].m_Text == "{" ? 1 : m_Tokens[i].m_Text == "}" ? -1 : 0;
    }
    while (Peek().m_Kind != Token::Kind::End)
    {
        if (braceDepth <= 0)
        {
            if (At("}"))
            {
                return Recovery::Resume;
            }
            if (m_Position > memberStart && (At("fn") || At("pub") || At("type")))
            {
                return Recovery::Resume;
            }
            if (Eat(";"))
            {
                return Recovery::Resume;
            }
        }
        if (Eat("{"))
        {
            ++braceDepth;
        }
        else if (Eat("}"))
        {
            if (--braceDepth <= 0)
            {
                return Recovery::Resume;
            }
        }
        else
        {
            Take();
        }
    }
    return Recovery::Resume;
}

auto Parser::ConformanceStatementStart() const -> bool
{
    if (!StatementWord(m_Position))
    {
        return false;
    }
    size_t i = PathEnd(m_Position);
    if (i < m_Tokens.size() && m_Tokens[i].m_Text == "<")
    {
        const auto [k_Close, k_Rem] = AngleGroup(i);
        if (k_Close < 0 || k_Rem != 0)
        {
            return false; // aborted, or a `>>` run closed past the group (old: depth
                          // < 0)
        }
        i = static_cast<size_t>(k_Close) + 1;
    }
    return i < m_Tokens.size() && m_Tokens[i].m_Text == "impl";
}

auto Parser::BoundedStatementHead() const -> bool
{
    if (!StatementWord(m_Position))
    {
        return false;
    }
    const size_t k_Open = PathEnd(m_Position);
    if (k_Open >= m_Tokens.size() || m_Tokens[k_Open].m_Text != "<")
    {
        return false;
    }
    const long long k_Close = AngleGroup(k_Open).m_Close;
    if (k_Close < 0)
    {
        return false;
    }
    for (auto i = k_Open + 2; i < static_cast<size_t>(k_Close); ++i)
    {
        if (m_Tokens[i].m_Text == ":" && StatementWord(i - 1))
        {
            return true;
        }
    }
    return false;
}

auto Parser::PathEnd(size_t k) const -> size_t
{
    if (m_PathEnds.empty())
    {
        m_PathEnds.assign(m_Tokens.size(), 0);
    }
    std::vector<size_t> chain;
    size_t j = k;
    while (m_PathEnds[j] == 0 && j + 2 < m_Tokens.size() && m_Tokens[j + 1].m_Text == "::" && StatementWord(j + 2))
    {
        chain.push_back(j);
        ++m_StatementScanned;
        j += 2;
    }
    const size_t k_End = m_PathEnds[j] != 0 ? m_PathEnds[j] : j + 1;
    m_PathEnds[j] = k_End;
    for (const size_t k_C : chain)
    {
        m_PathEnds[k_C] = k_End;
    }
    return k_End;
}

auto Parser::AngleGroup(size_t q0) const -> Parser::AngleClose
{
    if (m_AngleCloses.empty())
    {
        m_AngleCloses.assign(m_Tokens.size(), AngleClose{});
    }
    if (m_AngleCloses[q0].m_Close != -2)
    {
        return m_AngleCloses[q0];
    }
    struct Frame
    {
        size_t m_Q;
        long long m_Depth; // angle frames
        char m_Closer;     // bracket frames: ')' / ']'; 0 = angle frame
    };
    std::vector<Frame> frames{{q0, 1, 0}};
    const auto k_AbortAll = [&]
    {
        for (const auto& f : frames)
        {
            m_AngleCloses[f.m_Q] = {-1, 0};
        }
        frames.clear();
    };
    // The top frame lost `levels` at token c: close every frame that reaches
    // depth <= 0.
    const auto k_Drop = [&](size_t c, long long levels)
    {
        while (!frames.empty())
        {
            frames.back().m_Depth -= levels;
            if (frames.back().m_Depth > 0)
            {
                return;
            }
            levels = -frames.back().m_Depth;
            m_AngleCloses[frames.back().m_Q] = {static_cast<long long>(c), levels};
            frames.pop_back();
        }
    };
    size_t i = q0 + 1;
    while (!frames.empty())
    {
        ++m_StatementScanned;
        if (i >= m_Tokens.size())
        {
            k_AbortAll();
            break;
        }
        const auto& x = m_Tokens[i].m_Text;
        const char k_Closer = frames.back().m_Closer;
        if (m_Tokens[i].m_Kind == Token::Kind::End || x == "{" || x == "}" || x == "=" || (x == ";" && k_Closer != ']'))
        {
            k_AbortAll();
            break;
        }
        if (x == "(" || x == "[" || (k_Closer == 0 && x == "<"))
        {
            if (const auto k_Known = m_AngleCloses[i]; k_Known.m_Close == -1)
            {
                k_AbortAll();
                break;
            }
            else if (k_Known.m_Close >= 0)
            {
                i = static_cast<size_t>(k_Known.m_Close);
                if (x == "<")
                {
                    k_Drop(i, k_Known.m_Rem);
                }
            }
            else if (x == "<")
            {
                frames.push_back({i, 1, 0});
            }
            else
            {
                frames.push_back({i, 0, x == "(" ? ')' : ']'});
            }
        }
        else if (x == ")" || x == "]")
        {
            if (k_Closer != x.front())
            {
                k_AbortAll();
                break;
            }
            m_AngleCloses[frames.back().m_Q] = {static_cast<long long>(i), 0};
            frames.pop_back();
        }
        else if (k_Closer != 0)
        {
            // inside brackets: `<` / `>` are not angles
        }
        else if (!x.empty() && x.front() == '>' && x.find_first_not_of('>') == std::string::npos)
        {
            k_Drop(i, static_cast<long long>(x.size()));
        }
        ++i;
    }
    return m_AngleCloses[q0];
}

auto Parser::Recover(size_t origin, RecoverySite site) -> Parser::Recovery
{
    DropEmbeds(origin);
    m_Builtins.clear(); // H3.1a: a failed declaration's stack is not "unattached"
                        // (E0801)
    m_UserAnnotations.clear();
    if (!CanRecover())
    {
        return Recovery::Propagate;
    }
    const bool k_Declaration = site == RecoverySite::Declaration;
    if (m_Position == origin && Peek().m_Kind != Token::Kind::End)
    {
        Take();
    }
    int braces = 0;
    static const std::set<std::string> k_StatementStarts = {"let",   "var",      "if",    "while", "for",    "return",
                                                            "break", "continue", "match", "defer", "discard"};
    while (Peek().m_Kind != Token::Kind::End)
    {
        if (braces == 0)
        {
            if (k_Declaration && (At("fn") || At("pub") || At("const") || At("type") || At("struct") || At("enum") ||
                                  At("drop") || At("interface") || At("impl") || ConformanceStatementStart()))
            {
                return Recovery::Resume;
            }
            if (!k_Declaration && (At("}") || k_StatementStarts.contains(Peek().m_Text)))
            {
                return Recovery::Resume;
            }
            if (!k_Declaration && Eat(";"))
            {
                return Recovery::Resume;
            }
        }
        if (Eat("{"))
        {
            ++braces;
        }
        else if (Eat("}"))
        {
            if (braces > 0)
            {
                --braces;
            }
            else if (k_Declaration)
            {
                return Recovery::Resume;
            }
        }
        else
        {
            Take();
        }
    }
    return Recovery::Resume;
}

auto Parser::ForeignTokenNote(const std::string& x) const -> const char*
{
    const auto& found = Peek().m_Text;
    if (found == "?")
    {
        return "Agni propagates an error with a prefix `try`: `let v = try f();` "
               "(no postfix "
               "`?`)";
    }
    if (found == "!" && m_Position > 0 && m_Tokens[m_Position - 1].m_Kind == Token::Kind::Word &&
        m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "(")
    {
        return "Agni has no macros (`name!(..)`); call a function";
    }
    if (x == "{" && found == "-" && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == ">")
    {
        return "Agni writes the result type after `:`: `fn f(x: i32): i32 { .. }`";
    }
    // SA.8 (D-C307): Zig's `errdefer f();` reads as the expression `errdefer`
    // missing a `;`.
    if (x == ";" && m_Position > 0 && m_Tokens[m_Position - 1].m_Text == "errdefer")
    {
        return "Agni has no `errdefer`: clean up through an owner's `drop`, a "
               "`defer` whose "
               "call checks a success flag, or a `linear` guard the success path "
               "consumes";
    }
    return nullptr;
}

void Parser::ValidateIdentifier(const Token& token)
{
    if (token.m_Kind != Token::Kind::Word || ReservedWord(token.m_Text))
    {
        if (token.m_Text == "mut")
        {
            FailNote("E0003", "expected identifier", token.m_Span,
                     "a binding that changes is `var x = ..`; `let` never reassigns (no "
                     "`let mut`)");
            return;
        }
        if (token.m_Text == "new" && m_Position > 0 && &token == &m_Tokens[m_Position] &&
            m_Tokens[m_Position - 1].m_Text == "::")
        {
            FailNote("E0003", "expected identifier", token.m_Span,
                     "type members use `.`: `Type.new()`; `::` only qualifies modules");
            return;
        }
        if (token.m_Kind == Token::Kind::Word && ReservedWord(token.m_Text))
        {
            Fail("E0003", "expected identifier, found reserved keyword '" + token.m_Text + "'", token.m_Span);
            return;
        }
        Fail("E0003", "expected identifier", token.m_Span);
    }
}

auto Parser::ParseLazyBody(const Function& f) -> S
{
    m_LocalNames.clear();
    for (const auto& p : f.m_Parameters)
    {
        m_LocalNames.push_back(p.m_Name);
    }
    m_TypeParameterNames.clear();
    // The file parse recorded this body as portable when it left each flag alone
    // or found it already set by an earlier fn; this parser starts with every
    // flag false, so seed them.
    m_RangeValueUsed = m_InclusiveRangeUsed = m_TextLiterals = m_CTextLiterals = m_LayoutQueryUsed = true;
    const auto k_Mark = SaveBodyMark();
    auto body = ParseBlock();
    if (m_Stopped)
    {
        return nullptr;
    }
    const bool k_Ok = f.m_BodyPortable ? BodyUnchanged(k_Mark) : BodyModuleSideEffectsClear(k_Mark);
    if (Peek().m_Kind != Token::Kind::End || !k_Ok)
    {
        return nullptr;
    }
    return body;
}

} // namespace Agni::SyntaxInternal
