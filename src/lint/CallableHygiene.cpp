#include "lint/CallableHygiene.hpp"

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

auto TypeMentionsParam(const Type& t, std::string_view paramName, const Program* program = nullptr) -> bool
{
    if (t.m_Form == Type::Form::Parameter && t.m_Name.Str() == paramName)
    {
        return true;
    }
    if (t.m_Element && TypeMentionsParam(*t.m_Element, paramName, program))
    {
        return true;
    }
    if (t.m_Error && TypeMentionsParam(*t.m_Error, paramName, program))
    {
        return true;
    }
    if (t.m_Params)
    {
        for (const auto& pTy : *t.m_Params)
        {
            if (TypeMentionsParam(pTy, paramName, program))
            {
                return true;
            }
        }
    }
    if (t.m_Args)
    {
        for (const auto& arg : *t.m_Args)
        {
            if (TypeMentionsParam(arg.m_Type, paramName, program))
            {
                return true;
            }
        }
    }
    if (program && t.m_Form == Type::Form::Named)
    {
        bool foundType = false;
        if (program->m_Structures)
        {
            if (const auto k_It = program->m_Structures->find(t.m_Name); k_It != program->m_Structures->end())
            {
                foundType = true;
                if (k_It->second->m_Tuple)
                {
                    for (const auto& f : k_It->second->m_Fields)
                    {
                        if (TypeMentionsParam(f.m_Type, paramName, program))
                        {
                            return true;
                        }
                    }
                }
                for (const auto& arg : k_It->second->m_InstanceArgs)
                {
                    if (TypeMentionsParam(arg, paramName, program))
                    {
                        return true;
                    }
                }
            }
        }
        if (!foundType && program->m_Enumerations)
        {
            if (const auto k_It = program->m_Enumerations->find(t.m_Name); k_It != program->m_Enumerations->end())
            {
                foundType = true;
                for (const auto& arg : k_It->second->m_InstanceArgs)
                {
                    if (TypeMentionsParam(arg, paramName, program))
                    {
                        return true;
                    }
                }
            }
        }
        if (!foundType && t.m_Traits && t.m_Traits->m_Parametric)
        {
            return true;
        }
    }
    return false;
}

auto FindGenericRefSpan(const std::string& text, const GenericParam& gp) -> std::optional<Span>
{
    if (gp.m_Span.m_Start == 0 || gp.m_Span.m_Start > text.size())
    {
        return std::nullopt;
    }
    const auto k_IsIdentCont = [](char c)
    {
        const unsigned char k_U = static_cast<unsigned char>(c);
        return (k_U >= 'a' && k_U <= 'z') || (k_U >= 'A' && k_U <= 'Z') || (k_U >= '0' && k_U <= '9') || k_U == '_';
    };
    size_t pos = gp.m_Span.m_Start;
    while (pos > 0 && (text[pos - 1] == ' ' || text[pos - 1] == '\t' || text[pos - 1] == '\r' || text[pos - 1] == '\n'))
    {
        --pos;
    }
    if (pos < 3 || text.compare(pos - 3, 3, "ref") != 0)
    {
        return std::nullopt;
    }
    const size_t k_RefStart = pos - 3;
    if (k_RefStart > 0 && k_IsIdentCont(text[k_RefStart - 1]))
    {
        return std::nullopt;
    }
    return Span{k_RefStart, gp.m_Span.m_Start};
}

auto FindFnBoundTokenSpan(const std::string& text, const GenericParam& gp, size_t limit, std::string_view expected)
    -> std::optional<Span>
{
    if (gp.m_Span.m_End >= limit || limit > text.size())
    {
        return std::nullopt;
    }
    auto isIdentStart = [](char c)
    {
        const unsigned char k_U = static_cast<unsigned char>(c);
        return (k_U >= 'a' && k_U <= 'z') || (k_U >= 'A' && k_U <= 'Z') || k_U == '_';
    };
    const auto k_IsIdentCont = [&](char c)
    {
        const unsigned char k_U = static_cast<unsigned char>(c);
        return isIdentStart(c) || (k_U >= '0' && k_U <= '9');
    };
    size_t pos = gp.m_Span.m_End;
    const auto k_SkipTrivia = [&]()
    {
        while (pos < limit)
        {
            const char k_Ch = text[pos];
            if (k_Ch == ' ' || k_Ch == '\t' || k_Ch == '\r' || k_Ch == '\n')
            {
                ++pos;
                continue;
            }
            if (pos + 1 < limit && k_Ch == '/' && text[pos + 1] == '/')
            {
                pos += 2;
                while (pos < limit && text[pos] != '\n')
                {
                    ++pos;
                }
                continue;
            }
            if (pos + 1 < limit && k_Ch == '/' && text[pos + 1] == '*')
            {
                pos += 2;
                while (pos + 1 < limit && (text[pos] != '*' || text[pos + 1] != '/'))
                {
                    ++pos;
                }
                pos = (pos + 1 < limit) ? (pos + 2) : limit;
                continue;
            }
            break;
        }
    };
    k_SkipTrivia();
    if (pos >= limit || text[pos] != ':')
    {
        return std::nullopt;
    }
    ++pos;

    size_t parenDepth = 0;
    size_t bracketDepth = 0;
    size_t angleDepth = 0;
    while (pos < limit)
    {
        k_SkipTrivia();
        if (pos >= limit)
        {
            break;
        }
        const char k_Ch = text[pos];
        if (k_Ch == '"' || k_Ch == '\'')
        {
            const char k_Quote = k_Ch;
            ++pos;
            while (pos < limit)
            {
                if (text[pos] == '\\' && pos + 1 < limit)
                {
                    pos += 2;
                    continue;
                }
                if (text[pos] == k_Quote)
                {
                    ++pos;
                    break;
                }
                ++pos;
            }
            continue;
        }
        if (parenDepth == 0 && bracketDepth == 0 && angleDepth == 0 &&
            (k_Ch == ',' || k_Ch == '=' || k_Ch == '>' || k_Ch == ')'))
        {
            break;
        }
        if (k_Ch == '(')
        {
            ++parenDepth;
            ++pos;
            continue;
        }
        if (k_Ch == ')')
        {
            if (parenDepth > 0)
            {
                --parenDepth;
            }
            ++pos;
            continue;
        }
        if (k_Ch == '[')
        {
            ++bracketDepth;
            ++pos;
            continue;
        }
        if (k_Ch == ']')
        {
            if (bracketDepth > 0)
            {
                --bracketDepth;
            }
            ++pos;
            continue;
        }
        if (k_Ch == '<')
        {
            ++angleDepth;
            ++pos;
            continue;
        }
        if (k_Ch == '>')
        {
            if (angleDepth > 0)
            {
                --angleDepth;
            }
            ++pos;
            continue;
        }
        if (isIdentStart(k_Ch))
        {
            const size_t k_IdStart = pos;
            while (pos < limit && k_IsIdentCont(text[pos]))
            {
                ++pos;
            }
            if (parenDepth == 0 && bracketDepth == 0 && angleDepth == 0 &&
                text.compare(k_IdStart, pos - k_IdStart, expected) == 0)
            {
                const size_t k_IdEnd = pos;
                k_SkipTrivia();
                if (pos < limit && text[pos] == '(')
                {
                    return Span{k_IdStart, k_IdEnd};
                }
            }
            continue;
        }
        ++pos;
    }
    return std::nullopt;
}

} // namespace

void CheckCallableHygieneUnit(const Program& program, const Unit& unit, std::vector<Diagnostic>& out)
{
    if (!unit.m_Source)
    {
        return;
    }
    const auto& source = *unit.m_Source;
    const std::string& text = source.m_Text;
    std::vector<std::pair<size_t, size_t>> seenRefSpans;
    const auto k_CheckRedundantFnRef = [&](const Function& f)
    {
        const auto& generics = f.m_Generics;
        for (size_t gpIdx = f.m_OwnerGenerics; gpIdx < generics.size(); ++gpIdx)
        {
            const auto& gp = generics[gpIdx];
            if (!gp.m_Ref || (!gp.m_FnBound && !gp.m_FnSignature) || gp.m_TransferBound || gp.m_OwnedBound ||
                TypeMentionsParam(f.m_Result, gp.m_Name, &program))
            {
                continue;
            }
            const bool k_NestedParam = std::ranges::any_of(
                f.m_Parameters,
                [&](const Parameter& param)
                {
                    const Type& t = param.m_Type;
                    const bool k_Whole = t.m_Form == Type::Form::Parameter ||
                                         (t.Reference() && t.m_Element && t.m_Element->m_Form == Type::Form::Parameter);
                    return !k_Whole && TypeMentionsParam(t, gp.m_Name, &program);
                });
            if (k_NestedParam)
            {
                continue;
            }
            const auto k_Rm = FindGenericRefSpan(text, gp);
            if (!k_Rm || k_Rm->m_Start >= k_Rm->m_End)
            {
                continue;
            }
            const auto k_Key = std::pair<size_t, size_t>{k_Rm->m_Start, k_Rm->m_End};
            if (std::find(seenRefSpans.begin(), seenRefSpans.end(), k_Key) != seenRefSpans.end())
            {
                continue;
            }
            seenRefSpans.push_back(k_Key);

            Diagnostic d;
            d.m_Code = DiagnosticRules::k_CallableRedundantRef.m_Code;
            d.m_Message = "redundant `ref` on `" + gp.m_Name + "`: `Fn` bounds imply `ref`";
            d.m_Span = *k_Rm;
            d.m_Location = source.Locate(d.m_Span);
            d.m_Fix = std::string{};
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = DiagnosticRules::k_CallableRedundantRef.m_Kind;
            facts.m_Rule = DiagnosticRules::k_CallableRedundantRef.m_Name;
            facts.m_Operation = "declare-bound";
            facts.m_Place = gp.m_Name;
            facts.m_Notes.emplace_back("Remove `ref`; callable bounds without `+ Transfer` already allow borrowed "
                                       "captures.");
            out.push_back(std::move(d));
        }
    };

    auto satAdd = [](uint8_t a, uint8_t b) -> uint8_t
    {
        const unsigned k_Sum = static_cast<unsigned>(a) + static_cast<unsigned>(b);
        return k_Sum >= 2U ? uint8_t{2} : static_cast<uint8_t>(k_Sum);
    };

    struct FlowResult
    {
        uint8_t m_Fallthrough = 0;
        uint8_t m_ExitCalls = 0;
        bool m_Exits = false;
        [[nodiscard]]
        auto MaxCalls() const -> uint8_t
        {
            return std::max(m_Fallthrough, m_ExitCalls);
        }
    };

    for (const auto& f : unit.m_Module.m_Functions)
    {
        if (f.m_Poisoned || f.m_Placeholder || f.m_Instance || f.m_AsyncBody != nullptr || f.m_DefaultBodyTemplate ||
            f.m_DefaultTemplate != nullptr || f.m_DynInterface != nullptr || f.m_Builtin || f.m_SummarySkipped ||
            f.m_PartialBody)
        {
            continue;
        }
        k_CheckRedundantFnRef(f);
        if (!f.m_Body)
        {
            continue;
        }
        const size_t k_DeclLimit =
            (f.m_Body->m_Span.m_Start > f.m_Span.m_Start && f.m_Body->m_Span.m_Start <= f.m_Span.m_End)
                ? f.m_Body->m_Span.m_Start
                : f.m_Span.m_End;

        for (size_t gpIdx = f.m_OwnerGenerics; gpIdx < f.m_Generics.size(); ++gpIdx)
        {
            const auto& gp = f.m_Generics[gpIdx];
            if ((!gp.m_FnBound && !gp.m_FnSignature) || gp.m_FnBoundOnce || gp.m_ShareBound || gp.m_CopyBound ||
                gp.m_PlainBound || !gp.m_Interfaces.empty() || TypeMentionsParam(f.m_Result, gp.m_Name, &program))
            {
                continue;
            }
            std::optional<size_t> matchingParam;
            bool ineligible = false;
            bool byValue = false;
            bool mutRef = false;
            for (size_t pIdx = 0; pIdx < f.m_Parameters.size(); ++pIdx)
            {
                const auto& param = f.m_Parameters[pIdx];
                if (!TypeMentionsParam(param.m_Type, gp.m_Name, &program))
                {
                    continue;
                }
                if (matchingParam.has_value())
                {
                    ineligible = true;
                    break;
                }
                if (param.m_Type.m_Form == Type::Form::Parameter && param.m_Type.m_Name.Str() == gp.m_Name)
                {
                    byValue = true;
                }
                else if (param.m_Type.m_Form == Type::Form::MutableReference && param.m_Type.m_Element &&
                         param.m_Type.m_Element->m_Form == Type::Form::Parameter &&
                         param.m_Type.m_Element->m_Name.Str() == gp.m_Name)
                {
                    mutRef = true;
                }
                else
                {
                    ineligible = true;
                    break;
                }
                matchingParam = pIdx;
            }
            if (ineligible || !matchingParam.has_value())
            {
                continue;
            }
            const Parameter& targetParam = f.m_Parameters[*matchingParam];
            auto isTargetExpr = [&](const Expr& ex)
            {
                if (ex.m_Kind != Expr::Kind::Name)
                {
                    return false;
                }
                if (targetParam.m_Symbol >= 0 && ex.m_Symbol >= 0)
                {
                    return ex.m_Symbol == targetParam.m_Symbol;
                }
                return ex.m_Text == targetParam.m_Name;
            };
            auto isDirectBoundCallee = [&](const Expr* arg0) -> bool
            {
                if (!arg0)
                {
                    return false;
                }
                const Expr* inner = arg0;
                if ((inner->m_Kind == Expr::Kind::Borrow || inner->m_Kind == Expr::Kind::Move) &&
                    inner->m_Args.size() == 1)
                {
                    inner = inner->m_Args[0].Get();
                    if (mutRef && inner && inner->m_Kind == Expr::Kind::Dereference && inner->m_Args.size() == 1)
                    {
                        inner = inner->m_Args[0].Get();
                    }
                }
                return inner && isTargetExpr(*inner);
            };

            bool safeUsage = true;
            std::function<FlowResult(const Stmt*)> stmtCalls;
            auto exprCalls = [&](auto& self, const Expr* e) -> uint8_t
            {
                if (!e || !safeUsage)
                {
                    return 0;
                }
                if (e->m_Kind == Expr::Kind::Name && isTargetExpr(*e))
                {
                    safeUsage = false;
                    return 0;
                }
                if (e->m_Kind == Expr::Kind::Call && e->m_LinkName == k_ClosureBoundCall && !e->m_Args.empty() &&
                    isDirectBoundCallee(e->m_Args[0].Get()))
                {
                    uint8_t total = 1;
                    for (size_t aIdx = 1; aIdx < e->m_Args.size(); ++aIdx)
                    {
                        total = satAdd(total, self(self, e->m_Args[aIdx].Get()));
                    }
                    total = satAdd(total, self(self, e->m_Count.get()));
                    total = satAdd(total, self(self, e->m_UpdateBase.Get()));
                    return total;
                }
                if (e->m_Kind == Expr::Kind::Match)
                {
                    uint8_t total = 0;
                    total = satAdd(total, self(self, e->m_Count.get()));
                    total = satAdd(total, self(self, e->m_UpdateBase.Get()));
                    for (const auto& arg : e->m_Args)
                    {
                        total = satAdd(total, self(self, arg.Get()));
                    }
                    uint8_t priorGuards = 0;
                    uint8_t armMax = 0;
                    for (const auto& arm : e->m_Arms)
                    {
                        if (!arm)
                        {
                            continue;
                        }
                        const uint8_t k_GuardC = self(self, arm->m_Guard.Get());
                        const uint8_t k_BodyC =
                            satAdd(self(self, arm->m_Expr.Get()),
                                   arm->m_Body ? stmtCalls(arm->m_Body.Get()).MaxCalls() : uint8_t{0});
                        const uint8_t k_ArmTotal = satAdd(priorGuards, satAdd(k_GuardC, k_BodyC));
                        armMax = std::max(armMax, k_ArmTotal);
                        priorGuards = satAdd(priorGuards, k_GuardC);
                    }
                    armMax = std::max(armMax, priorGuards);
                    return satAdd(total, armMax);
                }
                uint8_t total = self(self, e->m_Count.get());
                total = satAdd(total, self(self, e->m_UpdateBase.Get()));
                for (const auto& arg : e->m_Args)
                {
                    total = satAdd(total, self(self, arg.Get()));
                }
                for (const auto& arm : e->m_Arms)
                {
                    if (arm)
                    {
                        total = satAdd(total, self(self, arm->m_Guard.Get()));
                        total = satAdd(total, self(self, arm->m_Expr.Get()));
                    }
                }
                return total;
            };

            stmtCalls = [&](const Stmt* st) -> FlowResult
            {
                if (!st || !safeUsage)
                {
                    return {};
                }
                if (st->m_Kind == Stmt::Kind::Block)
                {
                    FlowResult acc;
                    for (const auto& sub : st->m_Statements)
                    {
                        if (acc.m_Exits || !safeUsage)
                        {
                            break;
                        }
                        const FlowResult k_Step = stmtCalls(sub.Get());
                        acc.m_ExitCalls = std::max(acc.m_ExitCalls, satAdd(acc.m_Fallthrough, k_Step.m_ExitCalls));
                        acc.m_Fallthrough = satAdd(acc.m_Fallthrough, k_Step.m_Fallthrough);
                        acc.m_Exits = k_Step.m_Exits;
                    }
                    if (acc.m_Exits)
                    {
                        acc.m_Fallthrough = 0;
                    }
                    return acc;
                }
                if (st->m_Kind == Stmt::Kind::If || st->m_Kind == Stmt::Kind::IfLet)
                {
                    const uint8_t k_CondC = exprCalls(exprCalls, st->m_Condition.Get());
                    const FlowResult k_T = stmtCalls(st->m_Body.Get());
                    const FlowResult k_Oth = st->m_Otherwise ? stmtCalls(st->m_Otherwise.Get()) : FlowResult{};
                    const bool k_AllExits = k_T.m_Exits && k_Oth.m_Exits;
                    uint8_t exitC = 0;
                    if (k_T.m_Exits || k_T.m_ExitCalls > 0)
                    {
                        exitC = std::max(exitC, satAdd(k_CondC, k_T.m_ExitCalls));
                    }
                    if (k_Oth.m_Exits || k_Oth.m_ExitCalls > 0)
                    {
                        exitC = std::max(exitC, satAdd(k_CondC, k_Oth.m_ExitCalls));
                    }
                    const uint8_t k_BranchFall = std::max(k_T.m_Exits ? uint8_t{0} : k_T.m_Fallthrough,
                                                          k_Oth.m_Exits ? uint8_t{0} : k_Oth.m_Fallthrough);
                    const uint8_t k_FallC = k_AllExits ? uint8_t{0} : satAdd(k_CondC, k_BranchFall);
                    return {k_FallC, exitC, k_AllExits};
                }
                if (st->m_Kind == Stmt::Kind::While || st->m_Kind == Stmt::Kind::For ||
                    st->m_Kind == Stmt::Kind::ConstFor)
                {
                    const FlowResult k_InitR = stmtCalls(st->m_Init.Get());
                    const uint8_t k_LoopC = satAdd(
                        exprCalls(exprCalls, st->m_Condition.Get()),
                        satAdd(stmtCalls(st->m_Increment.Get()).MaxCalls(), stmtCalls(st->m_Body.Get()).MaxCalls()));
                    if (k_InitR.m_Exits)
                    {
                        return {0, k_InitR.m_ExitCalls, true};
                    }
                    const uint8_t k_MaxLoop = k_LoopC > 0 ? uint8_t{2} : k_InitR.m_Fallthrough;
                    return {k_MaxLoop, k_InitR.m_ExitCalls, false};
                }
                uint8_t total = exprCalls(exprCalls, st->m_Expr.Get());
                total = satAdd(total, exprCalls(exprCalls, st->m_Condition.Get()));
                total = satAdd(total, exprCalls(exprCalls, st->m_Place.Get()));
                total = satAdd(total, stmtCalls(st->m_Body.Get()).MaxCalls());
                total = satAdd(total, stmtCalls(st->m_Otherwise.Get()).MaxCalls());
                for (const auto& sub : st->m_Statements)
                {
                    total = satAdd(total, stmtCalls(sub.Get()).MaxCalls());
                }
                if (st->m_Kind == Stmt::Kind::Return || st->m_Kind == Stmt::Kind::Break ||
                    st->m_Kind == Stmt::Kind::Continue)
                {
                    return {0, total, true};
                }
                return {total, 0, false};
            };

            const FlowResult k_BodyFlow = stmtCalls(f.m_Body.Get());
            const uint8_t k_TotalCalls = k_BodyFlow.MaxCalls();
            if (!safeUsage || k_TotalCalls == 0)
            {
                continue;
            }
            std::string targetKind;
            bool fixSafe = false;
            if (k_TotalCalls == 1 && byValue && !gp.m_FnBoundLending)
            {
                targetKind = "FnOnce";
                fixSafe = true;
            }
            else if (!gp.m_FnBoundMutable)
            {
                targetKind = "FnMut";
                fixSafe = targetParam.m_MutableBinding || mutRef;
            }
            else
            {
                continue;
            }

            const std::string k_CurrentKind = gp.m_FnBoundMutable ? "FnMut" : "Fn";
            const auto k_BoundSpan = FindFnBoundTokenSpan(text, gp, k_DeclLimit, k_CurrentKind);
            if (!k_BoundSpan)
            {
                continue;
            }
            const std::string k_DisplayParam = gp.m_Name.starts_with("$Fn") ? targetParam.m_Name : gp.m_Name;

            Diagnostic d;
            d.m_Code = DiagnosticRules::k_CallableStricterBound.m_Code;
            d.m_Message = "callable bound `";
            d.m_Message += k_CurrentKind;
            d.m_Message += "` on `";
            d.m_Message += k_DisplayParam;
            d.m_Message += "` is stricter than needed; `";
            d.m_Message += targetKind;
            d.m_Message += "` suffices";
            d.m_Span = *k_BoundSpan;
            d.m_Location = source.Locate(d.m_Span);
            if (fixSafe)
            {
                d.m_Fix = targetKind;
            }
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = DiagnosticRules::k_CallableStricterBound.m_Kind;
            facts.m_Rule = DiagnosticRules::k_CallableStricterBound.m_Name;
            facts.m_Operation = "declare-bound";
            facts.m_Place = k_DisplayParam;
            std::string note = "Relax `";
            note += k_CurrentKind;
            note += "` to `";
            note += targetKind;
            note += '`';
            if (fixSafe)
            {
                note += '.';
            }
            else
            {
                note += " (with `var ";
                note += targetParam.m_Name;
                note += "` or `&mut ";
                note += gp.m_Name;
                note += "`).";
            }
            facts.m_Notes.push_back(std::move(note));
            out.push_back(std::move(d));
        }
    }
}

} // namespace Agni
