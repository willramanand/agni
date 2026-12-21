#include "model/Declarations.hpp"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::ValidCHeaderSpec(std::string_view raw) -> bool
{
    if (raw.empty())
    {
        return false;
    }
    for (const char k_RawC : raw)
    {
        const auto k_C = static_cast<unsigned char>(k_RawC);
        if (k_C < 0x20 || k_C > 0x7E)
        {
            return false;
        }
    }
    std::string_view inner = raw;
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
    {
        inner = inner.substr(1, inner.size() - 2);
    }
    if (inner.empty() || inner.find('<') != std::string_view::npos || inner.find('>') != std::string_view::npos ||
        inner.find('\\') != std::string_view::npos || inner.find(':') != std::string_view::npos ||
        inner.front() == '/' || inner.back() == '/')
    {
        return false;
    }
    size_t posSeg = 0;
    while (posSeg < inner.size())
    {
        const size_t k_Next = inner.find('/', posSeg);
        const std::string_view k_Seg =
            k_Next == std::string_view::npos ? inner.substr(posSeg) : inner.substr(posSeg, k_Next - posSeg);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == "..")
        {
            return false;
        }
        if (k_Next == std::string_view::npos)
        {
            break;
        }
        posSeg = k_Next + 1;
    }
    return true;
}

auto Parser::ParseCHeaderSpec(Token& outTok) -> std::string
{
    if (Peek().m_Kind != Token::Kind::Text || Peek().m_Text.empty() || Peek().m_Text.front() != '"' ||
        Peek().m_Text.starts_with("\"\"\""))
    {
        Fail("E0003", "expected single-line string literal C header path", Peek().m_Span);
        return {};
    }
    outTok = Take();
    std::string headerSpec;
    if (!TryDecodeText(m_Source, outTok, headerSpec))
    {
        m_Stopped = true;
        return {};
    }
    if (!ValidCHeaderSpec(headerSpec))
    {
        Fail("E0003", "invalid C header path '" + headerSpec + "'", outTok.m_Span);
        return {};
    }
    return headerSpec;
}

auto Parser::DeriveCImportAlias(std::string_view rawSpec, Span span) -> std::string
{
    std::string_view inner = rawSpec;
    if (inner.size() >= 2 && inner.front() == '<' && inner.back() == '>')
    {
        inner = inner.substr(1, inner.size() - 2);
    }
    if (const size_t k_Slash = inner.find_last_of("/\\"); k_Slash != std::string_view::npos)
    {
        inner.remove_prefix(k_Slash + 1);
    }
    if (const size_t k_Dot = inner.rfind('.'); k_Dot != std::string_view::npos && k_Dot > 0)
    {
        inner = inner.substr(0, k_Dot);
    }
    std::string alias;
    alias.reserve(inner.size());
    for (const char k_C : inner)
    {
        alias.push_back((Alpha(k_C) || (!alias.empty() && Digit(k_C))) ? k_C : '_');
    }
    if (!ValidIdentifier(alias))
    {
        Fail("E0003", "cannot derive identifier alias from C header '" + std::string(rawSpec) + "'", span);
        return {};
    }
    return alias;
}

void Parser::PushCImport(Module& m, std::string alias, std::string headerSpec, Span span,
                         std::vector<TargetPredicate> conditions, bool publicImport)
{
    m_ImportAliases.insert(alias);
    m.m_Imports.push_back(
        {"c." + alias, std::move(alias), span, std::move(conditions), publicImport, std::move(headerSpec)});
}

auto Parser::ParsePath(size_t* qualifiers) -> std::string
{
    auto name = ParseIdentifier().m_Text;
    if (m_Stopped)
    {
        return {};
    }
    while (Eat("::"))
    {
        name += '.' + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return {};
        }
        if (qualifiers)
        {
            ++*qualifiers;
        }
    }
    return name;
}

auto Parser::ParseImportTree(const std::string& prefix, std::vector<ImportItem>& out) -> bool
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return false;
    }
    const auto k_Start = Peek().m_Span.m_Start;
    auto name = ParseIdentifier().m_Text;
    if (m_Stopped)
    {
        return false;
    }
    if (!prefix.empty())
    {
        name = prefix + '.' + name;
    }
    while (Eat("::"))
    {
        if (At("{"))
        {
            const auto k_Open = Take();
            Mark(k_Open, SyntaxLayout::Role::List);
            if (At("}"))
            {
                const auto k_Close = Take(); // resync then resumes at the `;`
                Fail("E0003", "an import group lists at least one name", {k_Open.m_Span.m_Start, k_Close.m_Span.m_End});
                return false;
            }
            do
            {
                ParseImportTree(name, out);
                if (m_Stopped)
                {
                    return false;
                }
            } while (Eat(",") && !At("}"));
            Need("}");
            return !m_Stopped;
        }
        if (At("*"))
        {
            Fail("E0003", "glob imports are not supported; name each item: import a::{X, Y};", Peek().m_Span);
            return false;
        }
        name += '.' + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return false;
        }
    }
    if (At("."))
    {
        Fail("E0003", "imports use '::'; migrate dotted module paths", Peek().m_Span);
        return false;
    }
    const auto k_Dot = name.find_last_of('.');
    auto alias = name.substr(k_Dot == std::string::npos ? 0 : k_Dot + 1);
    if (Eat("as"))
    {
        alias = ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return false;
        }
    }
    out.push_back({std::move(name), std::move(alias), {k_Start, m_Tokens[m_Position - 1].m_Span.m_End}});
    return false;
}

auto Parser::ParseModule() -> Module
{
    Module m;
    // RF1.b (D1030): `@target::os("windows") module m;` gates the whole module.
    m.m_TargetConditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return m;
    }
    RefuseUnattached();
    if (m_Stopped)
    {
        return m;
    }
    Need("module");
    if (m_Stopped)
    {
        return m;
    }
    const auto k_Root = Peek().m_Span;
    m.m_Name = ParsePath();
    if (m_Stopped)
    {
        return m;
    }
    if (m.m_Name == "std" || m.m_Name.starts_with("std."))
    {
        m.m_DeclaredStdRoot = k_Root;
    }
    if (At("."))
    {
        Fail("E0003", "module paths use '::'; migrate dotted module declarations", Peek().m_Span);
        return m;
    }
    Need(";");
    if (m_Stopped)
    {
        return m;
    }
    bool declarationsStarted = false;
    while (Peek().m_Kind != Token::Kind::End)
    {
        const auto k_Origin = m_Position;
        // A module declaration cannot capture parameters of an earlier function.
        m_LocalNames.clear();
        m_Pending = {};
        m_Partial.reset();
        ParseTopLevelItem(m, declarationsStarted);
        if (m_Stopped)
        {
            if (Recover(k_Origin, RecoverySite::Declaration) == Recovery::Propagate)
            {
                return m;
            }
            m_Stopped = false;
            KeepFailed(m);
        }
    }
    RefuseUnattached();
    if (m_Stopped)
    {
        return m;
    }
    // R4d d3 slice 4: literal order (`$closure<N>`), so an enclosing closure's
    // body checks (and rewrites the nested literal) before the nested one, which
    // finishes parsing first.
    std::ranges::stable_sort(m_Closures, {},
                             [](const Function& f)
                             {
                                 return std::stoul(f.m_Name.substr(std::string_view("$closure").size()));
                             });
    for (auto& closure : m_Closures)
    {
        m.m_Functions.push_back(std::move(closure));
    }
    m_Closures.clear();
    if (m_RangeValueUsed)
    {
        m.m_Imports.push_back({LangItemSpec(LangItem::Range).m_Path, k_RangeAlias, {}, {}, false});
    }
    if (m_InclusiveRangeUsed)
    {
        m.m_Imports.push_back({LangItemSpec(LangItem::RangeInclusive).m_Path, k_InclusiveRangeAlias, {}, {}, false});
    }
    if (m_LayoutQueryUsed && m.m_Name != "std.memory.core")
    {
        m.m_Imports.push_back({"std.memory.core.size_of", "$size_of", {}, {}, false});
        m.m_Imports.push_back({"std.memory.core.align_of", "$align_of", {}, {}, false});
        m.m_Imports.push_back({"std.memory.core.offset_of", "$offset_of", {}, {}, false});
    }
    return m;
}

void Parser::ParseTopLevelItem(Module& m, bool& declarationsStarted)
{
    RefuseUnattached();
    if (m_Stopped)
    {
        return;
    }
    // h3-1a nit: a stacked declaration starts at its first `@`, built-in or
    // target.
    const auto k_DeclarationStart = Peek().m_Span.m_Start;
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return;
    }
    if ((!m_Builtins.empty() && !DirectiveAttachable()) || (!m_UserAnnotations.empty() && !UserAnnotationAttachable()))
    {
        RefuseUnattached(); // E0801 before the declaration parses (h3-1a nit)
        if (m_Stopped)
        {
            return;
        }
    }
    m_Pending.m_Start = k_DeclarationStart;
    m_Pending.m_Conditions = conditions;
    const bool k_PublicImport = At("pub") && m_Position + 1 < m_Tokens.size() &&
                                (m_Tokens[m_Position + 1].m_Text == "import" || IsAtImportCAt(m_Position + 1) ||
                                 IsConstImportCAt(m_Position + 1));
    if (k_PublicImport)
    {
        Eat("pub");
    }
    if (Eat("import"))
    {
        if (declarationsStarted)
        {
            Fail("E0003", "imports must precede other declarations", {k_DeclarationStart, Peek().m_Span.m_Start});
            return;
        }
        if (At("c") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Kind == Token::Kind::Text)
        {
            Take(); // `c`
            Token headerTok;
            const std::string k_HeaderSpec = ParseCHeaderSpec(headerTok);
            if (m_Stopped)
            {
                return;
            }
            std::string alias =
                Eat("as") ? ParseIdentifier().m_Text : DeriveCImportAlias(k_HeaderSpec, headerTok.m_Span);
            if (m_Stopped)
            {
                return;
            }
            const auto k_End = Need(";").m_Span.m_End;
            if (m_Stopped)
            {
                return;
            }
            PushCImport(m, std::move(alias), k_HeaderSpec, {k_DeclarationStart, k_End}, std::move(conditions),
                        k_PublicImport);
            return;
        }
        std::vector<ImportItem> items;
        const bool k_Grouped = ParseImportTree({}, items);
        if (m_Stopped)
        {
            return;
        }
        const auto k_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        for (auto& item : items)
        {
            m_ImportAliases.insert(item.m_Alias);
            // D1104: a grouped item spans its own text (diagnostics, the editor
            // index); a flat import keeps the whole declaration.
            m.m_Imports.push_back({std::move(item.m_Path), std::move(item.m_Alias),
                                   k_Grouped ? item.m_Span : Span{k_DeclarationStart, k_End}, conditions,
                                   k_PublicImport});
        }
        return;
    }
    if (IsAtImportCAt(m_Position))
    {
        if (declarationsStarted)
        {
            Fail("E0003", "imports must precede other declarations", {k_DeclarationStart, Peek().m_Span.m_Start});
            return;
        }
        Mark(Take(), SyntaxLayout::Role::Prefix); // `@`
        ParseIdentifier();                        // `import_c`
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return;
        }
        Mark(k_Lparen, SyntaxLayout::Role::Tight);
        Token headerTok;
        const std::string k_HeaderSpec = ParseCHeaderSpec(headerTok);
        if (m_Stopped)
        {
            return;
        }
        Need(")");
        if (m_Stopped)
        {
            return;
        }
        std::string alias = Eat("as") ? ParseIdentifier().m_Text : DeriveCImportAlias(k_HeaderSpec, headerTok.m_Span);
        if (m_Stopped)
        {
            return;
        }
        const auto k_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        PushCImport(m, std::move(alias), k_HeaderSpec, {k_DeclarationStart, k_End}, std::move(conditions),
                    k_PublicImport);
        return;
    }
    if (IsConstImportCAt(m_Position))
    {
        Take(); // `const`
        std::string alias = ParseIdentifier().m_Text;
        Need("=");
        if (m_Stopped)
        {
            return;
        }
        Mark(Take(), SyntaxLayout::Role::Prefix); // `@`
        ParseIdentifier();                        // `import_c`
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return;
        }
        Mark(k_Lparen, SyntaxLayout::Role::Tight);
        Token headerTok;
        std::string headerSpec = ParseCHeaderSpec(headerTok);
        Need(")");
        const auto k_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        PushCImport(m, std::move(alias), std::move(headerSpec), {k_DeclarationStart, k_End}, std::move(conditions),
                    k_PublicImport);
        return;
    }
    declarationsStarted = true;
    if (At("static_assert"))
    {
        // H2.3a (spec section 13): parsed as the call the block statement form
        // is.
        auto assertion = ParseExpression();
        if (m_Stopped)
        {
            return;
        }
        const auto k_End = Need(";").m_Span.m_End;
        if (m_Stopped)
        {
            return;
        }
        if (assertion->m_Kind != Expr::Kind::Call)
        {
            Fail("E0003", "expected static_assert(condition, \"message\");", assertion->m_Span);
            return;
        }
        m.m_StaticAsserts.push_back({std::move(assertion), {k_DeclarationStart, k_End}, std::move(conditions)});
        return;
    }
    if (At("test") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Kind == Token::Kind::Text &&
        m_Tokens[m_Position + 1].m_Text.front() == '"')
    {
        auto testFn = ParseTestDeclaration(m, k_DeclarationStart, std::move(conditions));
        if (m_Stopped)
        {
            return;
        }
        m.m_Functions.push_back(std::move(testFn));
        return;
    }
    if (At("bench") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Kind == Token::Kind::Text &&
        m_Tokens[m_Position + 1].m_Text.front() == '"')
    {
        auto benchFn = BenchDeclaration(m, k_DeclarationStart, std::move(conditions));
        if (m_Stopped)
        {
            return;
        }
        m.m_Functions.push_back(std::move(benchFn));
        return;
    }
    Function f;
    f.m_Span = Peek().m_Span;
    f.m_Span.m_Start = k_DeclarationStart;
    f.m_TargetConditions = std::move(conditions);
    const auto k_ModifiersStart = Peek().m_Span.m_Start;
    StdOnlyNames stdOnly(m);
    f.m_PublicSymbol = ParseVisibility(&stdOnly.m_Written, &stdOnly.m_Package);
    if (m_Stopped)
    {
        return;
    }
    f.m_PackageOnly = stdOnly.m_Package;
    m_Pending.m_Visible = f.m_PublicSymbol;
    const auto k_IsReceiverMod = [](const std::string& w)
    {
        return w == "mut" || w == "move";
    };
    const auto k_ModThenFn = [&](size_t idx) -> bool
    {
        if (m_LanguageMode == LanguageMode::Beta2026)
        {
            while (idx < m_Tokens.size() && k_IsReceiverMod(m_Tokens[idx].m_Text))
            {
                ++idx;
            }
        }
        return idx < m_Tokens.size() && m_Tokens[idx].m_Text == "fn";
    };
    const auto k_InlineFnFollows = [&]()
    {
        size_t t = m_Position + 1;
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "const")
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "async")
        {
            ++t;
            if (t < m_Tokens.size() && m_Tokens[t].m_Text == "gen")
            {
                ++t;
            }
        }
        else if (t < m_Tokens.size() && m_Tokens[t].m_Text == "gen")
        {
            ++t;
        }
        if (t < m_Tokens.size() && m_Tokens[t].m_Text == "unsafe")
        {
            ++t;
        }
        if (m_LanguageMode == LanguageMode::Beta2026)
        {
            while (t < m_Tokens.size() && k_IsReceiverMod(m_Tokens[t].m_Text))
            {
                ++t;
            }
        }
        return t < m_Tokens.size() && m_Tokens[t].m_Text == "fn";
    };
    if ((At("inline") || At("noinline")) && k_InlineFnFollows())
    {
        const auto k_Kw = Take();
        std::string prefix = k_ModifiersStart < k_Kw.m_Span.m_Start
                                 ? m_Source.m_Text.substr(k_ModifiersStart, k_Kw.m_Span.m_Start - k_ModifiersStart)
                                 : std::string{};
        while (!prefix.empty() &&
               (prefix.back() == ' ' || prefix.back() == '\t' || prefix.back() == '\r' || prefix.back() == '\n'))
        {
            prefix.pop_back();
        }
        const Span k_FixSpan = prefix.empty() ? k_Kw.m_Span : Span{k_ModifiersStart, k_Kw.m_Span.m_End};
        auto d = DiagnosticRules::Error(
            m_Source, DiagnosticRules::k_CodegenInlineKeyword, k_FixSpan,
            "`" + k_Kw.m_Text + "` modifier has moved to `@codegen::" + k_Kw.m_Text + "`", "declare-inline-hint",
            "Move `" + k_Kw.m_Text + "` to `@codegen::" + k_Kw.m_Text + "` before the function declaration.");
        d.m_Fix = "@codegen::" + k_Kw.m_Text + (prefix.empty() ? "" : " " + prefix);
        Fail(std::move(d));
        return;
    }
    // L-7 slice 3: `[pub] const fn f(..)` is a function evaluable at compile
    // time.
    const bool k_ConstFn =
        At("const") && (m_LanguageMode == LanguageMode::Beta2026
                            ? k_ModThenFn(m_Position + 1)
                            : (m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn"));
    if (k_ConstFn)
    {
        Take();
        f.m_ConstFn = true;
    }
    else if (Eat("const"))
    {
        ParseConstDeclaration(m, f);
        return;
    }
    if (Eat("type"))
    {
        ParseTypeOrAssocDeclaration(m, f);
        return;
    }
    // R4-13 (D948): `ref enum` / `linear enum` / `linear ref enum` (`ref` and
    // `linear` are plain words elsewhere).
    const bool k_LinearEnum = At("linear") && m_Position + 1 < m_Tokens.size() &&
                              (m_Tokens[m_Position + 1].m_Text == "enum" ||
                               (m_Tokens[m_Position + 1].m_Text == "ref" && m_Position + 2 < m_Tokens.size() &&
                                m_Tokens[m_Position + 2].m_Text == "enum"));
    if (k_LinearEnum)
    {
        Take();
    }
    const bool k_RefEnum = At("ref") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "enum";
    if (k_RefEnum)
    {
        Take();
    }
    if (Eat("enum"))
    {
        ParseEnumDeclaration(m, f, k_LinearEnum, k_RefEnum);
        return;
    }
    if (Eat("distinct"))
    {
        ParseDistinctDeclaration(m, f);
        return;
    }
    // R6a.7 slice 3 (spec 14): `c enum E[: T] [impl I] { a = 1, .. }` = an
    // open distinct E: T (D-C240: T = c_int unless spelled); `c opaque N;` =
    // an incomplete C type (pointer use only).
    const bool k_CEnum = At("c") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "enum";
    const bool k_COpaque = At("c") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "opaque";
    if (k_CEnum || k_COpaque)
    {
        Take();
        Take();
        ParseCTypeDeclaration(m, f, k_CEnum, k_COpaque);
        return;
    }
    // L-7 slice 1 (spec 13): `reflect struct` / `reflect c struct`.
    const bool k_ReflectStruct = At("reflect") && m_Position + 1 < m_Tokens.size() &&
                                 (m_Tokens[m_Position + 1].m_Text == "struct" ||
                                  (m_Tokens[m_Position + 1].m_Text == "c" && m_Position + 2 < m_Tokens.size() &&
                                   m_Tokens[m_Position + 2].m_Text == "struct"));
    if (k_ReflectStruct)
    {
        Take();
    }
    // H3.1b2 (D-C57): `c struct` = a struct with target C layout; H3.1b3: `c
    // union` = the same record with every member at offset 0.
    const bool k_CStruct = At("c") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "struct";
    const bool k_CUnion = At("c") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "union";
    // R4b b6 (D113): `ref struct` = a struct that may hold borrows (`ref` is
    // a plain word elsewhere). DF.4a (spec 9 Linear): `linear struct` /
    // `linear ref struct` (`linear` is a plain word elsewhere).
    const bool k_LinearStruct = At("linear") && m_Position + 1 < m_Tokens.size() &&
                                (m_Tokens[m_Position + 1].m_Text == "struct" ||
                                 (m_Tokens[m_Position + 1].m_Text == "ref" && m_Position + 2 < m_Tokens.size() &&
                                  m_Tokens[m_Position + 2].m_Text == "struct"));
    if (k_LinearStruct)
    {
        Take();
    }
    const bool k_RefStruct =
        At("ref") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "struct";
    if (k_CStruct || k_CUnion || k_RefStruct)
    {
        Take();
    }
    if (k_CUnion)
    {
        Take(); // `union` is a plain word outside `c union`
    }
    if (k_CUnion || Eat("struct"))
    {
        ParseStructDeclaration(m, f, k_ReflectStruct, k_CStruct, k_CUnion, k_RefStruct, k_LinearStruct);
        return;
    }
    // R5.7b (D840): `unsafe interface I` (implementing it is the unsafe act).
    const bool k_UnsafeInterface =
        At("unsafe") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "interface";
    if (k_UnsafeInterface)
    {
        Take();
    }
    if (Eat("interface"))
    {
        ParseInterfaceDeclaration(m, f, k_UnsafeInterface);
        return;
    }
    bool cStorage = false; // R6a.7 slice 4: `extern C let / var`
    if ((At("extern") || At("export")) && m_Position + 1 < m_Tokens.size() &&
        m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word)
    {
        ParseCAbiPrefix(f, cStorage);
        if (m_Stopped)
        {
            return;
        }
    }
    if (!At("fn"))
    {
        if (ParseGlobalDeclaration(m, f, k_DeclarationStart, cStorage) || m_Stopped)
        {
            return;
        }
        if (Eat("drop"))
        {
            if (f.m_PublicSymbol)
            {
                Fail("E0003", "a destructor has no 'pub' modifier", f.m_Span);
                return;
            }
            f.m_DestructorTarget = "<pending>";
        }
    }
    if (ConformanceStatementStart() && f.m_DestructorTarget.empty())
    {
        ParseConformanceStatement(m, f);
        return;
    }
    bool writtenUnsafe = false;
    if (At("unsafe") && k_ModThenFn(m_Position + 1))
    {
        Take();
        f.m_UnsafeFunction = true;
        writtenUnsafe = true;
    }
    if (At("async") && (k_ModThenFn(m_Position + 1) ||
                        (m_LanguageMode == LanguageMode::Beta2026 && m_Position + 1 < m_Tokens.size() &&
                         m_Tokens[m_Position + 1].m_Text == "unsafe" && k_ModThenFn(m_Position + 2)) ||
                        (m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "gen" &&
                         m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 2].m_Text == "fn")))
    {
        Span asyncGenSpan = Take().m_Span;
        if (Eat("gen"))
        {
            asyncGenSpan.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            FailAsyncGenerator(asyncGenSpan, "`async gen fn` has been removed");
            return;
        }
        f.m_AsyncFunction = true;
    }
    else if (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")
    {
        const Span k_GenSpan = Take().m_Span;
        FailNote("E0901", "`gen fn` has been removed", k_GenSpan,
                 "implement `std::iter::Iterator` with `type Item = ...;` instead");
        return;
    }
    if (!writtenUnsafe && m_LanguageMode == LanguageMode::Beta2026 && At("unsafe") && k_ModThenFn(m_Position + 1))
    {
        Take();
        f.m_UnsafeFunction = true;
        writtenUnsafe = true;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && (At("mut") || At("move")) && k_ModThenFn(m_Position))
    {
        const auto k_FirstMod = Take();
        if (At("mut") || At("move"))
        {
            const auto k_SecondMod = Take();
            Fail("E0003",
                 "duplicate or conflicting receiver modifier '" + k_FirstMod.m_Text + " " + k_SecondMod.m_Text +
                     "' before 'fn'",
                 {k_FirstMod.m_Span.m_Start, k_SecondMod.m_Span.m_End});
            return;
        }
        f.m_WrittenReceiverMode = k_FirstMod.m_Text == "mut" ? Function::WrittenReceiverMode::Mutable
                                                             : Function::WrittenReceiverMode::ByValue;
    }
    if (!At("fn"))
    {
        // SA.11 (D-C305): Rust's `impl I for T` / `unsafe impl` is no item: the
        // plain E0003 plus the AX note naming the Agni conformance form.
        if (At("impl") ||
            (At("unsafe") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "impl"))
        {
            FailNote("E0003", "expected function or constant declaration", Peek().m_Span,
                     m_LanguageMode == LanguageMode::Beta2026
                         ? "a conformance is declared on the type: `struct T: I { .. }` "
                           "(or the statement `T impl I;`, `impl unsafe I` for an unsafe "
                           "interface) with each method at module scope as `fn T.m` / `fn T::m`"
                         : "a conformance is declared on the type: `struct T impl I { .. }` "
                           "(or the statement `T impl I;`, `impl unsafe I` for an unsafe "
                           "interface) with each method at module scope as `fn T.m`");
            return;
        }
        static const std::set<std::string> k_Later = {"enum",   "drop",    "c",   "extern", "export",
                                                      "unsafe", "reflect", "var", "let"};
        if (k_Later.contains(Peek().m_Text))
        {
            Fail("E0901", "declaration feature '" + Peek().m_Text + "' is not implemented", Peek().m_Span);
            return;
        }
        Fail("E0003", "expected function or constant declaration", Peek().m_Span);
        return;
    }
    ParseFunctionDeclaration(m, f, writtenUnsafe);
}

void Parser::KeepFailed(Module& m)
{
    const Span k_Span{m_Pending.m_Start, m_Position > 0 ? m_Tokens[m_Position - 1].m_Span.m_End : m_Pending.m_Start};
    const auto k_EmptyBody = [&]
    {
        auto body = MakeStmt();
        body->m_Kind = Stmt::Kind::Block;
        body->m_Span = {k_Span.m_End, k_Span.m_End};
        return body;
    };
    if (m_Partial)
    {
        m_Partial->m_PartialBody = true;
        m_Partial->m_Body = k_EmptyBody();
        m_Partial->m_Span.m_End = k_Span.m_End;
        m.m_Functions.push_back(std::move(*m_Partial));
        m_Partial.reset();
        return;
    }
    switch (m_Pending.m_Kind)
    {
    case Pending::Kind::None:
        return;
    case Pending::Kind::Function:
    {
        Function f;
        f.m_Name = m_Pending.m_Name;
        f.m_Span = k_Span;
        f.m_PublicSymbol = m_Pending.m_Visible;
        f.m_Result = Type{"void"};
        f.m_Body = k_EmptyBody();
        f.m_TargetConditions = std::move(m_Pending.m_Conditions);
        f.m_Poisoned = f.m_Placeholder = true;
        m.m_Functions.push_back(std::move(f));
        return;
    }
    case Pending::Kind::Constant:
    {
        Constant c{m_Pending.m_Name, {}, Type{}, nullptr, k_Span, m_Pending.m_Visible};
        c.m_TargetConditions = std::move(m_Pending.m_Conditions);
        c.m_Poisoned = c.m_Placeholder = true;
        m.m_Constants.push_back(std::move(c));
        return;
    }
    case Pending::Kind::Alias:
    {
        TypeAlias alias{m_Pending.m_Name, Type{}, k_Span, m_Pending.m_Visible};
        alias.m_TargetConditions = std::move(m_Pending.m_Conditions);
        alias.m_Poisoned = alias.m_Placeholder = true;
        m.m_Aliases.push_back(std::move(alias));
        return;
    }
    case Pending::Kind::Structure:
    {
        Structure structure;
        structure.m_Name = m_Pending.m_Name;
        structure.m_ModuleName = m.m_Name;
        structure.m_Span = k_Span;
        structure.m_PublicSymbol = m_Pending.m_Visible;
        structure.m_TargetConditions = std::move(m_Pending.m_Conditions);
        structure.m_Poisoned = structure.m_Placeholder = true;
        m.m_Structures.push_back(std::move(structure));
        return;
    }
    case Pending::Kind::Enumeration:
    {
        Enumeration enumeration;
        enumeration.m_Name = m_Pending.m_Name;
        enumeration.m_ModuleName = m.m_Name;
        enumeration.m_Span = k_Span;
        enumeration.m_PublicSymbol = m_Pending.m_Visible;
        enumeration.m_TargetConditions = std::move(m_Pending.m_Conditions);
        enumeration.m_Poisoned = enumeration.m_Placeholder = true;
        m.m_Enumerations.push_back(std::move(enumeration));
        return;
    }
    }
}

} // namespace Agni::SyntaxInternal
