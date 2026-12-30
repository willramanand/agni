// Optional project lints for `agni check --lint` and the editor.
// W0920 (D-C219): counting C-style `for` that `for (i in a..b)` says the same way.
// W0921 (D935): redundant `x as T` cast.
// W0922 (D1105): unused explicit `import`.
// W0923-W0929: bad-practice and receiver-view lints suppressed by intentionality comments/docs.

#include "lint/Lint.hpp"

#include "borrow/Results.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "language/Capabilities.hpp"
#include "lint/ApiStandardRules.hpp"
#include "lint/CallableHygiene.hpp"
#include "lint/DeclarationRules.hpp"
#include "lint/IntegerBounds.hpp"
#include "lint/LocalUses.hpp"
#include "lint/SafetyComments.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/StatementChecks.hpp"
#include "lint/UnitDeclarations.hpp"
#include "lint/UnitRules.hpp"
#include "LintPolicy.hpp"
#include "model/Ast.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "sema/CheckProgram.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

#include <algorithm>
#include <expected>
#include <array>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

struct Linter
{
    LintTargets& m_Targets;
    UnitRules& m_Rules;
    const Unit& m_Unit;
    const Program& m_Program;
    const Source& m_Source;
    const SourceIndex& m_Index;
    const std::unordered_set<const Function*>& m_ConformanceFns;
    std::vector<Span> m_MergedInactive;
    std::vector<Diagnostic>& m_Out;
    LocalUses m_UsedSymbols;
    Span m_CurrentFnSpan = {};
    bool m_CheckSafety = false;
    const Function* m_Enclosing = nullptr;
    Function* m_GenericFunction = nullptr;
    std::optional<BorrowResults::Storage> m_ResultStorage = std::nullopt;
    std::optional<const Function*> m_SliceEmpty = std::nullopt;
    std::optional<const Function*> m_OptionOkOr = std::nullopt;
    size_t m_LoopDepth = 0;
    IntegerGuards m_IntegerGuards = {};
    const bool k_QualityEnabled =
        std::any_of(m_Rules.m_Policy.m_Settings.begin() + static_cast<size_t>(Idiom::UnnecessaryMutability),
                    m_Rules.m_Policy.m_Settings.begin() + static_cast<size_t>(Idiom::UnnecessaryClone) + 1,
                    [](const auto& setting)
                    {
                        return setting.m_Level != LintLevel::Off;
                    });

    auto IsInactive(Span s) const -> bool
    {
        return SpanIsInactive(m_MergedInactive, s);
    }

    auto UsedInInactiveBlock(std::string_view name) const -> bool
    {
        const auto k_It = m_Index.m_CodeWords.find(name);
        if (k_It == m_Index.m_CodeWords.end())
        {
            return false;
        }
        for (const auto& s : k_It->second)
        {
            if (s.m_Start >= m_CurrentFnSpan.m_Start && s.m_End <= m_CurrentFnSpan.m_End && IsInactive(s))
            {
                return true;
            }
        }
        return false;
    }

    void Emit(std::string code, std::string message, Span span, std::optional<std::string> fix = std::nullopt)
    {
        Diagnostic d;
        d.m_Code = std::move(code);
        d.m_Message = std::move(message);
        d.m_Span = span;
        d.m_Location = m_Source.Locate(d.m_Span);
        d.m_Fix = std::move(fix);
        m_Out.push_back(std::move(d));
    }

    void CountingFor(const Stmt& st)
    {
        CheckCountingFor(m_Source, st, m_Out);
    }

    void CheckUnusedBinding(std::string_view name, int symbol, Span stmtSpan, Span idSpan)
    {
        if (name.empty() || name[0] == '_' || name[0] == '$' || symbol < 0 || m_UsedSymbols.Contains(symbol) ||
            UsedInInactiveBlock(name))
        {
            return;
        }
        static constexpr std::initializer_list<std::string_view> k_UnusedVarWords = {
            "unused", "keep", "kept", "guard", "raii", "drop", "hold", "alive", "placeholder", "todo", "fixme", "debug",
        };
        if (HasIntentionalComment(m_Source, m_Index, stmtSpan, "W0923", "unused_variable", k_UnusedVarWords))
        {
            return;
        }
        std::optional<std::string> fix;
        if (TextOf(m_Source, idSpan) == name)
        {
            fix = "_" + std::string(name);
        }
        Emit("W0923", "unused variable `" + std::string(name) + "`", idSpan, std::move(fix));
    }

    void CheckLossyCast(const Expr& e)
    {
        CheckLossyCastExpr(m_Program, m_Source, m_Index, m_IntegerGuards, e, m_Out);
    }

    void CheckDiscardedError(const Expr& e, Span statement)
    {
        CheckDiscardedErrorExpr(m_Program, m_Unit, m_Source, m_Index, m_Targets, m_Rules, m_MergedInactive,
                                m_UsedSymbols, e, statement);
    }

    void CheckNeedlessDiscard(const Stmt& st)
    {
        CheckNeedlessDiscardStmt(m_Program, m_Source, m_Index, m_Rules, m_MergedInactive, m_GenericFunction,
                                 m_ResultStorage, m_CurrentFnSpan, st);
    }

    void CheckRedundantReturnMove(const E& rootExpr, Span statement)
    {
        CheckRedundantReturnMoveExpr(m_Source, m_Index, m_Rules, m_MergedInactive, m_CurrentFnSpan, rootExpr,
                                     statement);
    }

#include "lint_idioms.inc"
#include "lint_quality.inc"
    // A continuing arm cannot export its own bounds. The negated predicate of
    // an unconditional early exit dominates the rest of this block.
    void VisitGuard(const Stmt& st)
    {
        const auto k_Before = m_IntegerGuards;
        Lambda(st.m_Condition.Get(), st.m_Span);
        m_IntegerGuards.Add(*st.m_Condition, true);
        Stmt(st.m_Body.Get());
        m_IntegerGuards = k_Before;
        m_IntegerGuards.Add(*st.m_Condition, false);
        Stmt(st.m_Otherwise.Get());
        m_IntegerGuards = k_Before;
        if (!st.m_Otherwise && st.m_Body && StmtTerminates(m_Source, *st.m_Body))
        {
            m_IntegerGuards.Add(*st.m_Condition, false);
        }
        else
        {
            m_IntegerGuards.InvalidateWritable();
        }
    }

    void Stmt(const Stmt* st, bool restrictionsOnly = false)
    {
        if (!st)
        {
            return;
        }
        if (!restrictionsOnly && st->m_Kind == Stmt::Kind::If && PlainGuard(st->m_Condition.Get()))
        {
            VisitGuard(*st);
            return;
        }
        if (m_IntegerGuards.m_Size == 0 && !st->m_RangeFor)
        {
            VisitStatement(st, restrictionsOnly);
            m_IntegerGuards.m_Size = 0;
            RememberAssertion(*st, restrictionsOnly);
            return;
        }
        const bool k_Simple =
            st->m_Kind == Stmt::Kind::Return || st->m_Kind == Stmt::Kind::Binding ||
            st->m_Kind == Stmt::Kind::Expression ||
            (st->m_Kind == Stmt::Kind::Assign && st->m_Place && st->m_Place->m_Kind == Expr::Kind::Name);
        if (k_Simple)
        {
            Touched effects;
            effects.Expr(st->m_Expr.Get());
            if (effects.m_Calls || !effects.m_Names.empty() || (st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Match))
            {
                m_IntegerGuards.InvalidateWritable();
            }
        }
        else if (st->m_Kind != Stmt::Kind::Block || st->m_UnsafeBlock || st->m_RangeFor || st->m_ForIn)
        {
            m_IntegerGuards.InvalidateWritable();
        }
        const auto k_Before = m_IntegerGuards;
        RangeBounds range;
        if (!restrictionsOnly && st->m_RangeFor && range.Read(*st))
        {
            range.m_Outer = m_IntegerGuards.m_Ranges;
            m_IntegerGuards.m_Ranges = &range;
        }
        VisitStatement(st, restrictionsOnly);
        m_IntegerGuards = k_Before;
        if (!k_Simple || st->m_Kind == Stmt::Kind::Assign)
        {
            m_IntegerGuards.InvalidateWritable();
        }
        RememberAssertion(*st, restrictionsOnly);
    }

    void RememberAssertion(const struct Stmt& st, bool restrictionsOnly)
    {
        if (restrictionsOnly || st.m_Kind != Stmt::Kind::Expression || !st.m_Expr ||
            st.m_Expr->m_Kind != Expr::Kind::PointerMethod || st.m_Expr->m_Text != "assert" ||
            st.m_Expr->m_Args.empty() || !PlainGuard(st.m_Expr->m_Args.front().Get()))
        {
            return;
        }
        m_IntegerGuards.Add(*st.m_Expr->m_Args.front(), true);
    }

    void VisitStatement(const struct Stmt* st, bool restrictionsOnly)
    {
        if (!st)
        {
            return;
        }
        if (m_Rules.k_Unsafe != LintLevel::Off && st->m_UnsafeBlock && !IsInactive(st->m_Span) &&
            TextOf(m_Source, st->m_Span).starts_with("unsafe"))
        {
            Diagnostic d;
            d.m_Span = {st->m_Span.m_Start, st->m_Span.m_Start + 6};
            d.m_Message = "explicit `unsafe` block in checked source";
            m_Rules.Report(std::move(d), DiagnosticRules::k_ExplicitUnsafeBlock, m_Rules.k_Unsafe, st->m_Span,
                           m_CurrentFnSpan);
        }
        if (!restrictionsOnly && st->m_Kind == Stmt::Kind::For)
        {
            if (m_Rules.m_Policy.m_Generated || !ManualIndex(*st))
            {
                CountingFor(*st);
            }
        }
        else if (st->m_Kind == Stmt::Kind::Discard && m_Rules.k_Discard != LintLevel::Off &&
                 (!restrictionsOnly || !PermitsProse(m_Rules.k_Discard)))
        {
            CheckNeedlessDiscard(*st);
        }
        else if (m_Rules.k_Move != LintLevel::Off && (!restrictionsOnly || !PermitsProse(m_Rules.k_Move)) &&
                 (st->m_Kind == Stmt::Kind::Return ||
                  (st->m_Kind == Stmt::Kind::Expression && st->m_Expr && st->m_Expr->m_Kind == Expr::Kind::Try &&
                   st->m_Expr->m_Text == "$return")))
        {
            CheckRedundantReturnMove(st->m_Expr, st->m_Span);
        }
        else if (!restrictionsOnly && st->m_Kind == Stmt::Kind::Binding && !st->m_DestructureEnd)
        {
            Span search = st->m_Span;
            if (st->m_Expr && st->m_Expr->m_Span.m_Start > search.m_Start && st->m_Expr->m_Span.m_Start < search.m_End)
            {
                search.m_End = st->m_Expr->m_Span.m_Start;
            }
            if (!st->m_DestructurePart)
            {
                const Span k_LetKw = FindIdentSpan(m_Source, search, st->m_MutableBinding ? "var" : "let");
                if (k_LetKw.m_End < search.m_End && TextOf(m_Source, k_LetKw) == (st->m_MutableBinding ? "var" : "let"))
                {
                    search.m_Start = k_LetKw.m_End;
                }
            }
            CheckUnusedBinding(st->m_Name, st->m_Symbol, st->m_Span, FindIdentSpan(m_Source, search, st->m_Name));
        }
        else if (!restrictionsOnly && st->m_Kind == Stmt::Kind::IfLet)
        {
            Span search = st->m_Span;
            if (st->m_Condition && st->m_Condition->m_Span.m_Start > search.m_Start &&
                st->m_Condition->m_Span.m_Start < search.m_End)
            {
                search.m_End = st->m_Condition->m_Span.m_Start;
            }
            const Span k_LetKw = FindIdentSpan(m_Source, search, "let");
            if (k_LetKw.m_End < search.m_End && TextOf(m_Source, k_LetKw) == "let")
            {
                search.m_Start = k_LetKw.m_End;
            }
            CheckUnusedBinding(st->m_Name, st->m_Symbol, st->m_Span, FindIdentSpan(m_Source, search, st->m_Name));
        }
        else if (!restrictionsOnly && st->m_Kind == Stmt::Kind::Block && !st->m_RangeFor && !st->m_ForIn)
        {
            if (m_CheckSafety && st->m_UnsafeBlock && !IsInactive(st->m_Span))
            {
                CheckUnsafeBlockSafety(*st);
            }
            static constexpr std::initializer_list<std::string_view> k_UnreachWords = {
                "unreachable", "dead",  "stub",     "placeholder", "todo",
                "fixme",       "debug", "fallback", "defensive",   "exhaustive",
            };
            bool ended = false;
            bool warned = false;
            for (size_t i = 0; i < st->m_Statements.size(); ++i)
            {
                const auto& s = st->m_Statements[i];
                if (!s || IsInactive(s->m_Span))
                {
                    continue;
                }
                if (ended)
                {
                    if (!warned && s->m_Span.m_Start < s->m_Span.m_End && !s->m_DestructureEnd &&
                        !s->m_DestructurePart &&
                        !HasIntentionalComment(m_Source, m_Index, s->m_Span, "W0926", "unreachable_code",
                                               k_UnreachWords))
                    {
                        Emit("W0926", "unreachable code after diverging statement", s->m_Span);
                    }
                    // W0926 only concerns the first unreachable statement. A restriction
                    // still applies to the remaining explicitly written source.
                    if (m_Rules.k_Recursion == LintLevel::Off && m_Rules.k_Unsafe == LintLevel::Off &&
                        m_Rules.k_Discard < LintLevel::Error && m_Rules.k_Move < LintLevel::Error)
                    {
                        return;
                    }
                    warned = true;
                    Stmt(s.Get(), true);
                    continue;
                }
                if (m_Enclosing && !m_Rules.m_Policy.m_Generated && !st->m_UnsafeBlock &&
                    !ConditionGatedBlock(m_Source, *st))
                {
                    const auto* next = i + 1 < st->m_Statements.size() ? st->m_Statements[i + 1].Get() : nullptr;
                    if (next && IsInactive(next->m_Span))
                    {
                        next = nullptr;
                    }
                    IdiomStatement(*s, next);
                    if (k_QualityEnabled)
                    {
                        QualityStatement(*s, next);
                    }
                }
                Stmt(s.Get());
                if (StmtTerminates(m_Source, *s))
                {
                    ended = true;
                }
            }
            return;
        }
        for (const auto& s : st->m_Statements)
        {
            Stmt(s.Get(), restrictionsOnly);
        }
        const bool k_Loop = k_QualityEnabled && (st->m_Kind == Stmt::Kind::While || st->m_Kind == Stmt::Kind::For);
        m_LoopDepth += k_Loop;
        Stmt(st->m_Body.Get(), restrictionsOnly);
        m_LoopDepth -= k_Loop;
        Stmt(st->m_Otherwise.Get(), restrictionsOnly);
        Stmt(st->m_Init.Get(), restrictionsOnly);
        Stmt(st->m_Increment.Get(), restrictionsOnly);
        Lambda(st->m_Expr.Get(), st->m_Span, restrictionsOnly);
        Lambda(st->m_Condition.Get(), st->m_Span, restrictionsOnly);
        Lambda(st->m_Place.Get(), st->m_Span, restrictionsOnly);
    }

    // W0921 (FR-135): removing a widening `expr as T` in a conversion context
    // lets `T` flow back into `expr` during checking, which can widen integer
    // or float operations (e.g. `((v *% K) >> 22) as usize` vs `v *% K` in usize).
    static auto CastOperandIsContextSensitive(const Expr* expr) -> bool
    {
        if (!expr)
        {
            return false;
        }
        switch (expr->m_Kind)
        {
        case Expr::Kind::Name:
        case Expr::Kind::Member:
        case Expr::Kind::Index:
        case Expr::Kind::Length:
        case Expr::Kind::Dereference:
        case Expr::Kind::PlaceValue:
        case Expr::Kind::Temporary:
        case Expr::Kind::PointerMethod:
        case Expr::Kind::Subslice:
            return false;
        case Expr::Kind::Call:
        case Expr::Kind::MethodCall:
            return expr->m_ContextualCall || expr->m_InstanceCall != nullptr;
        case Expr::Kind::Cast:
            // Implicit widening cast inserted by Coerce disappears on re-check;
            // an explicit inner `as U` fixes its own operand's expected type.
            if (!expr->m_Args.empty() && expr->m_Args[0] && expr->m_Args[0]->m_Span.m_End == expr->m_Span.m_End)
            {
                return CastOperandIsContextSensitive(expr->m_Args[0].Get());
            }
            return false;
        case Expr::Kind::Integer:
        case Expr::Kind::Float:
        case Expr::Kind::Boolean:
        case Expr::Kind::Unary:
        case Expr::Kind::Binary:
        case Expr::Kind::Match:
        case Expr::Kind::Try:
        case Expr::Kind::Await:
        case Expr::Kind::Borrow:
        case Expr::Kind::Move:
        case Expr::Kind::Initializer:
        case Expr::Kind::Null:
        case Expr::Kind::Present:
        case Expr::Kind::OptionalTest:
        case Expr::Kind::New:
        case Expr::Kind::Variant:
        case Expr::Kind::ArrayLiteral:
        case Expr::Kind::ArrayRepeat:
        case Expr::Kind::RawAddress:
            return true;
        }
        return true;
    }

    static auto CastChangesContextWidth(const Expr& cast) -> bool
    {
        if (cast.m_Args.size() != 1 || !cast.m_Args[0])
        {
            return true;
        }
        const Expr& operand = *cast.m_Args[0];
        if (operand.m_Type == cast.m_Type)
        {
            return false;
        }
        return CastOperandIsContextSensitive(&operand);
    }

    // SO.2 slice 2: W0921, `x as T` where the argument / returned value already converts to T
    // (same type or lossless widening, D935); the fix is the operand alone.
    void RedundantCast(const Expr& e, Span statement)
    {
        const auto k_Operand = TextOf(m_Source, e.m_Args[0]->m_Span);
        const auto k_Whole = TextOf(m_Source, e.m_Span);
        if (k_Operand.empty() || k_Whole.empty())
        {
            return;
        }
        Diagnostic d;
        d.m_Span = e.m_Span;
        d.m_Fix = std::string(k_Operand);
        d.m_Message =
            "redundant `as " + DisplayDiagnosticType(m_Program, e.m_Type) + "`: the value already converts here";
        m_Rules.Report(std::move(d), DiagnosticRules::k_RedundantConversion, m_Rules.k_Conversion, statement,
                       m_CurrentFnSpan);
    }

    // Match arms hold statement bodies and pattern bindings.
    void Lambda(const Expr* e, Span statement, bool restrictionsOnly = false)
    {
        if (!e)
        {
            return;
        }
        if (!restrictionsOnly && !m_Rules.m_Policy.m_Generated && !IsInactive(e->m_Span))
        {
            LengthTest(*e, statement);
            if (k_QualityEnabled)
            {
                QualityExpression(*e, statement);
            }
            if (e->m_Kind == Expr::Kind::Call)
            {
                BooleanRuns(*e, statement);
            }
            if (e->m_Kind == Expr::Kind::Match)
            {
                if (Enabled(Idiom::ManualTry) || Enabled(Idiom::NestedSuccessPath))
                {
                    ResultMatch(*e, statement);
                }
                NestedPattern(*e, statement);
            }
        }
        if (m_Rules.k_Recursion != LintLevel::Off && m_Enclosing &&
            (e->m_Kind == Expr::Kind::Call || e->m_Kind == Expr::Kind::MethodCall) && !IsInactive(e->m_Span))
        {
            // Generic calls point at the template even before concrete specialization.
            // Indirect calls have no direct link identity. Never infer a target from text.
            const bool k_Self =
                e->m_InstanceCall ? e->m_InstanceCall->m_Generic == m_Enclosing
                                  : !m_Enclosing->m_LinkName.empty() && e->m_LinkName.Str() == m_Enclosing->m_LinkName;
            if (k_Self)
            {
                Diagnostic d;
                d.m_Span = e->m_Span;
                d.m_Message = "direct recursive call to `" + m_Enclosing->m_Name +
                              "`; this restriction also covers calls with a base case";
                m_Rules.Report(std::move(d), DiagnosticRules::k_DirectRecursion, m_Rules.k_Recursion, statement,
                               m_CurrentFnSpan);
            }
        }
        if (!restrictionsOnly && e->m_RedundantCast)
        {
            if (m_Rules.k_Conversion != LintLevel::Off && !CastChangesContextWidth(*e))
            {
                RedundantCast(*e, statement);
            }
        }
        else if (!restrictionsOnly && e->m_Kind == Expr::Kind::Cast)
        {
            CheckLossyCast(*e);
        }
        else if (!restrictionsOnly && e->m_Kind == Expr::Kind::Match)
        {
            if (m_Rules.k_ErrorDiscard != LintLevel::Off)
            {
                CheckDiscardedError(*e, statement);
            }
        }
        if (e->m_Count)
        {
            Lambda(e->m_Count.get(), statement, restrictionsOnly);
        }
        if (e->m_UpdateBase)
        {
            Lambda(e->m_UpdateBase.Get(), statement, restrictionsOnly);
        }
        for (const auto& arm : e->m_Arms)
        {
            if (!arm)
            {
                continue;
            }
            for (size_t i = 0; !restrictionsOnly && i < arm->m_Bindings.size() && i < arm->m_Symbols.size(); ++i)
            {
                Span idSpan = arm->m_Span;
                AddPatternBindingSpans(m_Source, *arm, arm->m_Bindings[i], idSpan);
                CheckUnusedBinding(arm->m_Bindings[i], arm->m_Symbols[i], arm->m_Span, idSpan);
            }
            Lambda(arm->m_Guard.Get(), statement, restrictionsOnly);
            Lambda(arm->m_Expr.Get(), statement, restrictionsOnly);
            Stmt(arm->m_Body.Get(), restrictionsOnly);
        }
        // Only the right operand can rely on the short-circuit predicate.
        // A call or a write there may invalidate evidence about a mutable value.
        if (!restrictionsOnly && e->m_Kind == Expr::Kind::Binary && e->m_LinkName.Empty() &&
            (e->m_Text == "&&" || e->m_Text == "||") && e->m_Args.size() == 2 && PlainGuard(e->m_Args.front().Get()))
        {
            const auto& left = *e->m_Args.front();
            const auto* right = e->m_Args.back().Get();
            Lambda(&left, statement);
            const auto k_Before = m_IntegerGuards;
            if (ImmutableGuard(left) || PlainGuard(right))
            {
                m_IntegerGuards.Add(left, e->m_Text == "&&");
            }
            Lambda(right, statement);
            m_IntegerGuards = k_Before;
            return;
        }
        for (const auto& a : e->m_Args)
        {
            Lambda(a.Get(), statement, restrictionsOnly);
        }
    }

    void CheckUnsafeBlockSafety(const struct Stmt& st)
    {
        if (st.m_Span.m_Start >= st.m_Span.m_End || st.m_Span.m_End > m_Source.m_Text.size())
        {
            return;
        }
        Span headerEnd = st.m_Span;
        const size_t k_Le = LineEndOf(m_Source.m_Text, st.m_Span.m_Start);
        headerEnd.m_End = std::min(st.m_Span.m_End, k_Le);
        CheckSafetyTarget(m_Source, m_Index, st.m_Span, headerEnd, {}, "unsafe-block",
                          "untagged `unsafe` block; add a `/// SAFETY(<class>): ...` comment", m_Out);
    }

    void CheckReceiverView(const Function& f)
    {
        CheckReceiverViewFn(m_Program, m_Source, m_Index, f, m_Out);
    }

    void CheckFunction(Function& f)
    {
        if (f.m_Instance || f.m_Poisoned || f.m_PartialBody)
        {
            return;
        }
        m_CurrentFnSpan = f.m_Span;
        CheckReceiverView(f);
        if (!m_Rules.m_Policy.m_Generated && Enabled(Idiom::AmbiguousBooleanParameters))
        {
            BooleanParameters(f);
        }
        m_UsedSymbols.m_Symbols.clear();
        m_UsedSymbols.m_TrackMutations = !m_Rules.m_Policy.m_Generated && Enabled(Idiom::UnnecessaryMutability);
        CollectUsedSymbolsStmt(f.m_Body.Get(), m_UsedSymbols);

        const bool k_SkipParams = f.m_Builtin || f.m_DefaultBodyTemplate || f.m_CAbi != Function::CAbi::None ||
                                  !f.m_DestructorTarget.empty() || f.m_ConformanceStatement.has_value() ||
                                  !f.m_AlsoImplements.empty() || f.m_ConformanceQualifier.HasValue() ||
                                  f.m_HasDefaultBody || f.m_BoundInterface != nullptr || f.m_DynInterface != nullptr ||
                                  f.m_AsyncBody != nullptr || m_ConformanceFns.contains(&f);
        if (!k_SkipParams && f.m_Body)
        {
            static constexpr std::initializer_list<std::string_view> k_UnusedParamWords = {
                "unused", "ignored", "ignore",      "callback", "abi",  "signature", "interface",
                "trait",  "stub",    "placeholder", "reserved", "todo", "fixme",     "future",
            };
            for (const auto& p : f.m_Parameters)
            {
                if (p.m_Name.empty() || p.m_Name == "self" || p.m_Name[0] == '_' || p.m_Name[0] == '$' ||
                    p.m_Symbol < 0 || m_UsedSymbols.Contains(p.m_Symbol) || UsedInInactiveBlock(p.m_Name))
                {
                    continue;
                }
                if (HasIntentionalComment(m_Source, m_Index, p.m_Span, "W0924", "unused_parameter", k_UnusedParamWords,
                                          f.m_Doc))
                {
                    continue;
                }
                const Span k_IdSpan = FindIdentSpan(m_Source, p.m_Span, p.m_Name);
                std::optional<std::string> fix;
                if (TextOf(m_Source, k_IdSpan) == p.m_Name)
                {
                    fix = "_" + p.m_Name;
                }
                Emit("W0924", "unused parameter `" + p.m_Name + "`", k_IdSpan, std::move(fix));
            }
        }
        m_GenericFunction = f.m_Generics.empty() ? nullptr : &f;
        m_Enclosing = &f;
        Stmt(f.m_Body.Get());
        m_Enclosing = nullptr;
        m_CurrentFnSpan = {};
        m_ResultStorage.reset();
        m_GenericFunction = nullptr;
    }
};

} // namespace

auto Lint(const Program& program, const Source* only, bool checkFormat) -> std::vector<Diagnostic>
{
    auto result = TryLintWithPolicy(program, only, checkFormat, nullptr);
    if (!result)
    {
        Diagnostic diag;
        diag.m_Code = "E9000";
        diag.m_Message = std::move(result.error());
        diag.m_LintLevel = LintLevel::Error;
        return {std::move(diag)};
    }
    return std::move(*result);
}

auto TryLintWithPolicy(const Program& program, const Source* only, bool checkFormat, const SourcePlan* plan,
                       std::string_view generatedTree) -> std::expected<std::vector<Diagnostic>, std::string>
{
    std::vector<Diagnostic> out;
    if (program.m_Units.empty())
    {
        return out;
    }
    LintTargets targets;
    std::filesystem::path packageRoot;
    if (plan)
    {
        const auto k_It = plan->m_Packages.find(plan->m_EntryPackage);
        if (k_It == plan->m_Packages.end())
        {
            return std::unexpected("missing entry package in source plan");
        }
        packageRoot = k_It->second.m_Root;
    }
    LintResolver resolver(packageRoot, generatedTree);
    const auto& package = program.m_Units[0]->m_PackageId;
    std::unordered_set<const Function*> conformanceFns;
    for (const auto& entry : program.m_ConformanceMethods)
    {
        if (entry.second.first)
        {
            conformanceFns.insert(entry.second.first);
        }
    }
    std::unordered_set<std::string_view> unitNames;
    std::unordered_set<std::string_view> facadeNames;
    for (const auto& u : program.m_Units)
    {
        unitNames.insert(u->m_Module.m_Name);
        if ((u->m_ShippedStd || u->m_Module.m_Name == "std" || u->m_Module.m_Name.starts_with("std.")) &&
            IsStdFacadeUnit(*u))
        {
            facadeNames.insert(u->m_Module.m_Name);
        }
    }
    const auto k_SafetyLintEnv = TryAgniEnv("STD_SAFETY_LINT");
    if (!k_SafetyLintEnv)
    {
        return std::unexpected(k_SafetyLintEnv.error());
    }
    const bool k_StdSafetyLint =
        *k_SafetyLintEnv == std::optional<std::string>("1") || *k_SafetyLintEnv == std::optional<std::string>("error");
    for (const auto& unit : program.m_Units)
    {
        if (unit->m_PackageId != package || (only && unit->m_Source != only) ||
            (unit->m_ShippedStd && !program.m_Units[0]->m_ShippedStd))
        {
            continue;
        }
        const bool k_IsStdUnit =
            unit->m_ShippedStd || unit->m_Module.m_Name == "std" || unit->m_Module.m_Name.starts_with("std.");
        const bool k_CheckSafety = !k_IsStdUnit || k_StdSafetyLint;
        const auto k_Resolved = resolver.TryResolve(unit->m_Source->m_Path);
        if (!k_Resolved)
        {
            return std::unexpected(k_Resolved.error());
        }
        const LintPolicy& policy = **k_Resolved;
        if (checkFormat && !policy.m_Generated)
        {
            CheckLintFormat(*unit->m_Source, policy, out);
        }
        SourceIndex index;
        index.m_Structured = policy.m_Configured;
        ScanSource(*unit->m_Source, index);
        UnitRules rules{policy, *unit->m_Source, index, out};
        rules.Directives();
        const std::vector<Span> k_MergedInactive = MergeInactiveSpans(unit->m_InactiveSpans);
        if (rules.k_Imports != LintLevel::Off)
        {
            UnusedImports(program, *unit, rules);
        }
        Linter linter{targets,          rules, *unit, program, *unit->m_Source, index, conformanceFns,
                      k_MergedInactive, out,   {},    {},      k_CheckSafety};
        for (auto& f : unit->m_Module.m_Functions)
        {
            linter.CheckFunction(f);
        }
        for (const auto& c : unit->m_Module.m_Constants)
        {
            linter.Lambda(c.m_Expr.Get(), c.m_Span);
        }
        for (const auto& g : unit->m_Module.m_Globals)
        {
            linter.Lambda(g.m_Initializer.Get(), g.m_Span);
        }

        if ((unit->m_ShippedStd || unit->m_Module.m_Name == "std" || unit->m_Module.m_Name.starts_with("std.")) &&
            !facadeNames.contains(unit->m_Module.m_Name))
        {
            StdFacadeImports(*unit, facadeNames, unitNames, out);
        }
        if (rules.k_UnusedPrivate != LintLevel::Off)
        {
            DeadItems(*unit, rules, conformanceFns);
        }
        CheckApiStandardUnit(program, *unit, rules, index, conformanceFns, k_MergedInactive);
        rules.Finish();
        RedundantMarkerOverrides(*unit, out);
        CheckRedundantFromUnit(*unit, out);
        CheckCallableHygieneUnit(program, *unit, out);
        CheckDerefShadowUnit(program, *unit, conformanceFns, out);
        if (k_CheckSafety)
        {
            UnsafeMarkerSafety(*unit, index, k_MergedInactive, out);
        }
    }
    return out;
}

} // namespace Agni
