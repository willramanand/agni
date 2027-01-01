#include "sema/incremental/BodyCompatibility.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

namespace Agni
{

namespace
{
auto StmtHasConstFor(const Stmt& st) -> bool;

auto ExprHasConstFor(const Expr& ex) -> bool
{
    for (const auto& a : ex.m_Args)
    {
        if (a && ExprHasConstFor(*a))
        {
            return true;
        }
    }
    for (const auto& arm : ex.m_Arms)
    {
        if (!arm)
        {
            continue;
        }
        if (arm->m_Guard && ExprHasConstFor(*arm->m_Guard))
        {
            return true;
        }
        if (arm->m_Expr && ExprHasConstFor(*arm->m_Expr))
        {
            return true;
        }
        if (arm->m_Body && StmtHasConstFor(*arm->m_Body))
        {
            return true;
        }
    }
    return false;
}

auto StmtHasConstFor(const Stmt& st) -> bool
{
    if (st.m_Kind == Stmt::Kind::ConstFor)
    {
        return true;
    }
    for (const E* ex : {&st.m_Expr, &st.m_Condition, &st.m_Place})
    {
        if (*ex && ExprHasConstFor(**ex))
        {
            return true;
        }
    }
    for (const auto& child : st.m_Statements)
    {
        if (child && StmtHasConstFor(*child))
        {
            return true;
        }
    }
    for (const S* child : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
    {
        if (*child && StmtHasConstFor(**child))
        {
            return true;
        }
    }
    return false;
}

auto SameTokensOutsideBodies(const Source& oldSrc, const std::vector<Token>& oldTokens,
                             const std::vector<Span>& oldBodies, const Source& newSrc,
                             const std::vector<Token>& newTokens, const std::vector<Span>& newBodies) -> bool
{
    if (oldBodies.size() != newBodies.size())
    {
        return false;
    }
    const auto k_CheckIntervals = [](const std::vector<Span>& spans, size_t limit)
    {
        size_t prevEnd = 0;
        for (const auto& sp : spans)
        {
            if (sp.m_Start >= sp.m_End || sp.m_End > limit || sp.m_Start < prevEnd)
            {
                return false;
            }
            prevEnd = sp.m_End;
        }
        return true;
    };
    if (!k_CheckIntervals(oldBodies, oldSrc.m_Text.size()) || !k_CheckIntervals(newBodies, newSrc.m_Text.size()))
    {
        return false;
    }
    // Extract non-body token indices with sentinel (-1 - body_idx) where each
    // body sat.
    const auto k_Extract = [](const std::vector<Token>& toks, const std::vector<Span>& bodies,
                              std::vector<int64_t>& seq) -> bool
    {
        seq.clear();
        seq.reserve(toks.size());
        size_t bi = 0;
        bool inBody = false;
        bool sawOpen = false;
        bool sawClose = false;
        for (size_t ti = 0; ti < toks.size(); ++ti)
        {
            const auto& t = toks[ti];
            if (t.m_Kind == Token::Kind::End)
            {
                if (inBody)
                {
                    return false;
                }
                seq.push_back(static_cast<int64_t>(ti));
                continue;
            }
            if (bi < bodies.size() && t.m_Span.m_Start >= bodies[bi].m_Start && t.m_Span.m_End <= bodies[bi].m_End)
            {
                if (!inBody)
                {
                    if (t.m_Span.m_Start != bodies[bi].m_Start || t.m_Kind != Token::Kind::Symbol || t.m_Text != "{")
                    {
                        return false;
                    }
                    inBody = true;
                    sawOpen = true;
                    sawClose = false;
                    seq.push_back(-1 - static_cast<int64_t>(bi));
                }
                if (t.m_Span.m_End == bodies[bi].m_End)
                {
                    if (t.m_Kind != Token::Kind::Symbol || t.m_Text != "}")
                    {
                        return false;
                    }
                    sawClose = true;
                    inBody = false;
                    ++bi;
                }
                continue;
            }
            if (inBody)
            {
                return false; // token straddled body boundary
            }
            if (bi < bodies.size() && t.m_Span.m_Start >= bodies[bi].m_Start)
            {
                return false; // missed or straddled body interval
            }
            seq.push_back(static_cast<int64_t>(ti));
        }
        return !inBody && bi == bodies.size() && (bodies.empty() || (sawOpen && sawClose));
    };
    std::vector<int64_t> oldSeq;
    std::vector<int64_t> newSeq;
    if (!k_Extract(oldTokens, oldBodies, oldSeq) || !k_Extract(newTokens, newBodies, newSeq))
    {
        return false;
    }
    if (oldSeq.size() != newSeq.size())
    {
        return false;
    }
    for (size_t i = 0; i < oldSeq.size(); ++i)
    {
        if (oldSeq[i] < 0 || newSeq[i] < 0)
        {
            if (oldSeq[i] != newSeq[i])
            {
                return false;
            }
            continue;
        }
        const auto& ot = oldTokens[static_cast<size_t>(oldSeq[i])];
        const auto& nt = newTokens[static_cast<size_t>(newSeq[i])];
        if (ot.m_Kind != nt.m_Kind || ot.m_Text != nt.m_Text)
        {
            return false;
        }
        if (ot.m_Kind == Token::Kind::Text || ot.m_Kind == Token::Kind::Char)
        {
            if (ot.m_Span.m_End > oldSrc.m_Text.size() || nt.m_Span.m_End > newSrc.m_Text.size())
            {
                return false;
            }
            const std::string_view k_Os(oldSrc.m_Text.data() + ot.m_Span.m_Start, ot.m_Span.m_End - ot.m_Span.m_Start);
            const std::string_view k_Ns(newSrc.m_Text.data() + nt.m_Span.m_Start, nt.m_Span.m_End - nt.m_Span.m_Start);
            if (k_Os != k_Ns)
            {
                return false;
            }
        }
    }
    return true;
}

} // namespace

auto IsBodyOnlyCompatible(const Unit& oldUnit, const Source& newSource, const Module& newMod,
                          const std::vector<Token>& newTokens, std::vector<size_t>& replaceableFnIndices) -> bool
{
    replaceableFnIndices.clear();
    const auto& oldMod = oldUnit.m_Module;
    if (!oldUnit.m_Source || oldUnit.m_ShippedStd || !oldUnit.m_Embedded.empty())
    {
        return false;
    }
    if (oldMod.m_Inactive || newMod.m_Inactive || !oldMod.m_Embeds.empty() || !newMod.m_Embeds.empty() ||
        !oldMod.m_ConditionBlocks.empty() || !newMod.m_ConditionBlocks.empty() || !oldMod.m_TargetConditions.empty() ||
        !newMod.m_TargetConditions.empty() || oldMod.m_ConditionInputs != newMod.m_ConditionInputs)
    {
        return false;
    }
    if (oldMod.m_LanguageMode != newMod.m_LanguageMode || oldMod.m_Name != newMod.m_Name ||
        oldMod.m_Imports.size() != newMod.m_Imports.size())
    {
        return false;
    }
    for (size_t i = 0; i < oldMod.m_Imports.size(); ++i)
    {
        const auto& oi = oldMod.m_Imports[i];
        const auto& ni = newMod.m_Imports[i];
        if (oi.m_Path != ni.m_Path || oi.m_Alias != ni.m_Alias || oi.m_PublicSymbol != ni.m_PublicSymbol ||
            !oi.m_TargetConditions.empty() || !ni.m_TargetConditions.empty())
        {
            return false;
        }
    }
    if (oldMod.m_Functions.size() != newMod.m_Functions.size() ||
        oldMod.m_Structures.size() != newMod.m_Structures.size() ||
        oldMod.m_Enumerations.size() != newMod.m_Enumerations.size() ||
        oldMod.m_Constants.size() != newMod.m_Constants.size() || oldMod.m_Aliases.size() != newMod.m_Aliases.size() ||
        oldMod.m_Globals.size() != newMod.m_Globals.size() ||
        oldMod.m_Interfaces.size() != newMod.m_Interfaces.size() ||
        oldMod.m_Conformances.size() != newMod.m_Conformances.size() ||
        oldMod.m_AssociatedDefinitions.size() != newMod.m_AssociatedDefinitions.size() ||
        oldMod.m_StatementRecords.size() != newMod.m_StatementRecords.size() ||
        oldMod.m_ExplicitOwnerArgs.size() != newMod.m_ExplicitOwnerArgs.size() ||
        oldMod.m_StaticAsserts.size() != newMod.m_StaticAsserts.size() ||
        oldMod.m_StdOnly.size() != newMod.m_StdOnly.size() || oldMod.m_PkgOnly.size() != newMod.m_PkgOnly.size())
    {
        return false;
    }
    const auto k_SameSpanAndLine = [&](Span a, Span b)
    {
        if (a.m_Start != b.m_Start || a.m_End != b.m_End || a.m_End > oldUnit.m_Source->m_Text.size() ||
            b.m_End > newSource.m_Text.size())
        {
            return false;
        }
        if (oldUnit.m_Source->Locate(a).m_Start != newSource.Locate(b).m_Start)
        {
            return false;
        }
        const std::string_view k_Os(oldUnit.m_Source->m_Text.data() + a.m_Start, a.m_End - a.m_Start);
        const std::string_view k_Ns(newSource.m_Text.data() + b.m_Start, b.m_End - b.m_Start);
        return k_Os == k_Ns;
    };
    // Constants, static globals, and static_asserts keep their checked ASTs from
    // old_unit: require their spans and lines to stay exact against new_source.
    for (size_t i = 0; i < oldMod.m_Constants.size(); ++i)
    {
        if (!k_SameSpanAndLine(oldMod.m_Constants[i].m_Span, newMod.m_Constants[i].m_Span))
        {
            return false;
        }
    }
    for (size_t i = 0; i < oldMod.m_Globals.size(); ++i)
    {
        if (!k_SameSpanAndLine(oldMod.m_Globals[i].m_Span, newMod.m_Globals[i].m_Span))
        {
            return false;
        }
    }
    for (size_t i = 0; i < oldMod.m_StaticAsserts.size(); ++i)
    {
        if (!k_SameSpanAndLine(oldMod.m_StaticAsserts[i].m_Span, newMod.m_StaticAsserts[i].m_Span))
        {
            return false;
        }
    }
    if (!oldMod.m_SynthesizedMethods.empty())
    {
        for (size_t i = 0; i < oldMod.m_Conformances.size(); ++i)
        {
            if (!k_SameSpanAndLine(oldMod.m_Conformances[i].m_Span, newMod.m_Conformances[i].m_Span))
            {
                return false;
            }
        }
        for (size_t i = 0; i < oldMod.m_Interfaces.size(); ++i)
        {
            if (!k_SameSpanAndLine(oldMod.m_Interfaces[i].m_Span, newMod.m_Interfaces[i].m_Span))
            {
                return false;
            }
        }
    }
    std::vector<std::pair<Span, Span>> bodyPairs;
    bodyPairs.reserve(oldMod.m_Functions.size());
    for (size_t i = 0; i < oldMod.m_Functions.size(); ++i)
    {
        const auto& of = oldMod.m_Functions[i];
        const auto& nf = newMod.m_Functions[i];
        if (of.m_AsyncFunction || nf.m_AsyncFunction || of.m_Closure || nf.m_Closure || of.m_Placeholder ||
            nf.m_Placeholder || of.m_PartialBody || nf.m_PartialBody || of.m_Instance || nf.m_Instance || of.m_Poisoned)
        {
            return false;
        }
        if (of.m_Name != nf.m_Name || of.m_Parameters.size() != nf.m_Parameters.size() ||
            of.m_PublicSymbol != nf.m_PublicSymbol || of.m_ConstFn != nf.m_ConstFn || of.m_CAbi != nf.m_CAbi ||
            of.m_UnsafeFunction != nf.m_UnsafeFunction || of.m_NeverResult != nf.m_NeverResult ||
            of.m_Test != nf.m_Test || of.m_Bench != nf.m_Bench || of.m_PanicHook != nf.m_PanicHook ||
            of.m_InlineHint != nf.m_InlineHint || of.m_TargetFeatures != nf.m_TargetFeatures ||
            of.m_Builtin != nf.m_Builtin || of.m_ExpressionBody != nf.m_ExpressionBody)
        {
            return false;
        }
        const bool k_Replaceable = of.m_Generics.empty() && nf.m_Generics.empty() && of.m_OwnerGenerics == 0 &&
                                   !of.m_ConstFn && !of.m_Builtin && of.m_CAbi != Function::CAbi::Extern && of.m_Body &&
                                   nf.m_Body && of.m_Body->m_Kind == Stmt::Kind::Block &&
                                   nf.m_Body->m_Kind == Stmt::Kind::Block && !of.m_ExpressionBody &&
                                   !of.m_DefaultBodyTemplate && !of.m_HasDefaultBody && !StmtHasConstFor(*of.m_Body) &&
                                   !StmtHasConstFor(*nf.m_Body);
        if (k_Replaceable)
        {
            const Span k_OldSp = of.m_LazyBody.m_End != 0 ? of.m_LazyBody : of.m_Body->m_Span;
            const Span k_NewSp = nf.m_Body->m_Span;
            if (k_OldSp.m_Start >= k_OldSp.m_End || k_NewSp.m_Start >= k_NewSp.m_End)
            {
                return false;
            }
            replaceableFnIndices.push_back(i);
            bodyPairs.emplace_back(k_OldSp, k_NewSp);
        }
        else
        {
            // Non-replaceable fn (generic template, const fn, extern C fn, expression
            // body): keeps checked AST from old_unit, so it must NOT have been
            // summary-skipped and its span, line, and exact source substring must
            // stay identical.
            if (of.m_SummarySkipped || of.m_LazyBody.m_End != 0 || !k_SameSpanAndLine(of.m_Span, nf.m_Span))
            {
                return false;
            }
        }
    }
    if (replaceableFnIndices.empty())
    {
        return false;
    }
    std::sort(bodyPairs.begin(), bodyPairs.end(),
              [](const auto& a, const auto& b)
              {
                  return a.first.m_Start < b.first.m_Start;
              });
    std::vector<Span> oldBodies;
    std::vector<Span> newBodies;
    oldBodies.reserve(bodyPairs.size());
    newBodies.reserve(bodyPairs.size());
    for (const auto& [k_Os, k_Ns] : bodyPairs)
    {
        oldBodies.push_back(k_Os);
        newBodies.push_back(k_Ns);
    }
    // Lex old_unit's source into a scratch Source copy so we never touch
    // old_unit.source state.
    Source oldLexSrc{oldUnit.m_Source->m_Path, oldUnit.m_Source->m_Text, {}};
    std::vector<Token> oldTokens;
    if (!TryLex(oldLexSrc, oldTokens) || !oldLexSrc.m_Diagnostics.empty())
    {
        return false;
    }
    return SameTokensOutsideBodies(*oldUnit.m_Source, oldTokens, oldBodies, newSource, newTokens, newBodies);
}

} // namespace Agni
