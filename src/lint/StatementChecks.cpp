#include "lint/StatementChecks.hpp"

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/IntegerBounds.hpp"
#include "lint/LocalUses.hpp"
#include "lint/SourceIndex.hpp"
#include "lint/UnitRules.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/ReturnMove.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/ReceiverView.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{
namespace
{

void EmitLint(const Source& source, std::vector<Diagnostic>& out, std::string code, std::string message, Span span,
              std::optional<std::string> fix = std::nullopt)
{
    Diagnostic d;
    d.m_Code = std::move(code);
    d.m_Message = std::move(message);
    d.m_Span = span;
    d.m_Location = source.Locate(d.m_Span);
    d.m_Fix = std::move(fix);
    out.push_back(std::move(d));
}

// Only a resolved literal variant has a known raw value. An open C enum
// variable can contain a value outside the set of declared discriminants.
auto LiteralReprFits(const Program& program, const Expr& e, const Type& dst) -> bool
{
    if (e.m_Kind != Expr::Kind::PointerMethod || e.m_Text != "distinct_repr" || e.m_Args.size() != 1)
    {
        return false;
    }
    const auto& v = *e.m_Args.front();
    // Open C enumerators lower to a resolved representation round trip.
    if (v.m_Kind == Expr::Kind::PointerMethod && v.m_Text == "distinct_repr" && v.m_Args.size() == 1 &&
        v.m_Args.front()->m_Constant && v.m_Args.front()->m_Type == e.m_Type)
    {
        return IntegerFits(*v.m_Args.front()->m_Constant, dst.Bits(), dst.SignedInt());
    }
    if (v.m_Kind != Expr::Kind::Variant || v.m_Symbol < 0 || v.m_Type.m_Form != Type::Form::Named ||
        !program.m_Enumerations)
    {
        return false;
    }
    const auto k_It = program.m_Enumerations->find(v.m_Type.m_Name);
    const auto k_Ordinal = static_cast<size_t>(v.m_Symbol);
    if (k_It == program.m_Enumerations->end() || !k_It->second->m_ReprType ||
        k_Ordinal >= k_It->second->m_Variants.size())
    {
        return false;
    }
    const auto& choice = k_It->second->m_Variants[k_Ordinal];
    return IntegerFits(choice.m_HasDiscriminant ? choice.m_DiscriminantValue : Wide{k_Ordinal}, dst.Bits(),
                       dst.SignedInt());
}

auto BuiltinFailure(const Expr* expr) -> bool
{
    // The checker rewrites only the built-in assert. A user function called
    // assert, a debug-only check or an arbitrary predicate may return normally.
    return expr && expr->m_Kind == Expr::Kind::PointerMethod && expr->m_Text == "assert" && !expr->m_Args.empty() &&
           expr->m_Args[0]->m_Kind == Expr::Kind::Boolean && expr->m_Args[0]->m_Text == "false";
}

// A straight-line reporting helper may print diagnostics before failing.
// Do not infer termination by name, through indirect calls, or past any
// expression that could return from the enclosing function.
auto ReportingExpression(const Expr& e) -> bool
{
    if (!e.m_Arms.empty() || e.m_Kind == Expr::Kind::Try || e.m_Count)
    {
        return false;
    }
    return std::all_of(e.m_Args.begin(), e.m_Args.end(),
                       [](const auto& arg)
                       {
                           return arg && ReportingExpression(*arg);
                       });
}

auto AssertionFailure(const Program& program, const Unit& unit, LintTargets& targets,
                      const std::vector<Span>& mergedInactive, const Expr* expr) -> bool
{
    if (!expr || BuiltinFailure(expr))
    {
        return expr != nullptr;
    }
    const auto* target = targets.Find(program, *expr);
    if (!target || target->m_Owner != &unit || target->m_Function->m_AsyncFunction)
    {
        return false;
    }
    const auto* body = target->m_Function->m_Body.Get();
    if (!body || body->m_Kind != Stmt::Kind::Block || body->m_Statements.empty())
    {
        return false;
    }
    const auto& last = body->m_Statements.back();
    if (last->m_Kind != Stmt::Kind::Expression || !BuiltinFailure(last->m_Expr.Get()) ||
        SpanIsInactive(mergedInactive, last->m_Span))
    {
        return false;
    }
    return std::all_of(body->m_Statements.begin(), body->m_Statements.end() - 1,
                       [](const auto& stmt)
                       {
                           return (stmt->m_Kind == Stmt::Kind::Discard || stmt->m_Kind == Stmt::Kind::Expression) &&
                                  stmt->m_Expr && ReportingExpression(*stmt->m_Expr);
                       });
}

auto BoundValue(const Expr* e, int symbol) -> bool
{
    return e && e->m_Kind == Expr::Kind::Name && symbol >= 0 && e->m_Symbol == symbol;
}

auto PlainArm(const MatchArm& arm) -> bool
{
    return !arm.m_Wildcard && !arm.m_Guard && arm.m_Alternatives.empty() && !arm.m_OrGroup &&
           arm.m_TargetConditions.empty() && arm.m_FieldTests.empty();
}

auto ProjectsResult(const Expr& e) -> bool
{
    // An explicit two-arm success test or conversion to an optional uses the
    // discriminant. A default scalar or identical arms can still hide failure.
    if (e.m_Arms.size() != 2 || !e.m_Arms[0] || !e.m_Arms[1] || !PlainArm(*e.m_Arms[0]) || !PlainArm(*e.m_Arms[1]))
    {
        return false;
    }
    const MatchArm* success = e.m_Arms[0].Get();
    const MatchArm* failure = e.m_Arms[1].Get();
    if (success->m_Variant == ".err" || success->m_Variant == "err")
    {
        std::swap(success, failure);
    }
    if ((success->m_Variant != ".ok" && success->m_Variant != "ok") ||
        (failure->m_Variant != ".err" && failure->m_Variant != "err") || !success->m_Expr || !failure->m_Expr)
    {
        return false;
    }
    const auto& yes = *success->m_Expr;
    const auto& no = *failure->m_Expr;
    if (yes.m_Kind == Expr::Kind::Boolean && no.m_Kind == Expr::Kind::Boolean)
    {
        return yes.m_Text != no.m_Text;
    }
    return e.m_Type.m_Form == Type::Form::Optional && no.m_Kind == Expr::Kind::Null &&
           (yes.m_Kind == Expr::Kind::Present ||
            (success->m_Symbols.size() == 1 && BoundValue(&yes, success->m_Symbols.front()) &&
             yes.m_Type.m_Form != Type::Form::Optional));
}

auto HasArmRationale(const Source& source, Span span) -> bool
{
    // Accept prose attached directly to the error arm, regardless of which
    // verbs the author uses. Ignore headings, work markers and directives.
    const std::string_view k_Text = source.m_Text;
    if (span.m_Start >= k_Text.size())
    {
        return false;
    }
    size_t pos = LineStartOf(k_Text, span.m_Start);
    if (!LineIsBlank(k_Text.substr(pos, span.m_Start - pos)))
    {
        return false;
    }
    size_t words = 0;
    bool sentence = false;
    while (pos > 0)
    {
        const size_t k_Start = LineStartOf(k_Text, pos - 1);
        auto line = StripSpace(k_Text.substr(k_Start, pos - 1 - k_Start));
        if (!line.starts_with("//") || line.starts_with("///") || IsLintDirective(line))
        {
            break;
        }
        line = StripSpace(line.substr(2));
        const auto k_Lower = ToLowerAscii(line);
        if (line.empty() || k_Lower.find("todo") != std::string::npos || k_Lower.find("fixme") != std::string::npos ||
            k_Lower.find("xxx") != std::string::npos)
        {
            return false;
        }
        sentence = sentence || line.ends_with('.') || line.ends_with('!') || line.ends_with(')');
        bool inWord = false;
        for (const char k_C : line)
        {
            const bool k_Word = WordByte(k_C);
            words += k_Word && !inWord;
            inWord = k_Word;
        }
        pos = k_Start;
    }
    return sentence && words >= 4;
}

auto RvEntryCoveredBy(const ReceiverView& view, const ReceiverViewEntry& entry) -> bool
{
    for (const auto& allow : view.m_Entries)
    {
        if (allow.m_FieldIndices.size() <= entry.m_FieldIndices.size() &&
            std::equal(allow.m_FieldIndices.begin(), allow.m_FieldIndices.end(), entry.m_FieldIndices.begin()) &&
            (allow.m_Exclusive || !entry.m_Exclusive))
        {
            return true;
        }
    }
    return false;
}

auto BoundIsInvariant(const Expr& e, std::string_view counter, const Touched& touched) -> bool
{
    if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
    {
        return false;
    }
    if (e.m_Kind == Expr::Kind::Name && (e.m_Text == counter || touched.Has(e.m_Text)))
    {
        return false;
    }
    if (e.m_Count && !BoundIsInvariant(*e.m_Count, counter, touched))
    {
        return false;
    }
    if (e.m_UpdateBase && !BoundIsInvariant(*e.m_UpdateBase, counter, touched))
    {
        return false;
    }
    for (const auto& arg : e.m_Args)
    {
        if (arg && !BoundIsInvariant(*arg, counter, touched))
        {
            return false;
        }
    }
    for (const auto& arm : e.m_Arms)
    {
        if (arm && ((arm->m_Guard && !BoundIsInvariant(*arm->m_Guard, counter, touched)) ||
                    (arm->m_Expr && !BoundIsInvariant(*arm->m_Expr, counter, touched))))
        {
            return false;
        }
    }
    return true;
}

} // namespace

void CheckCountingFor(const Source& source, const Stmt& st, std::vector<Diagnostic>& out)
{
    const auto* init = st.m_Init.Get();
    const auto* cond = st.m_Condition.Get();
    const auto* step = st.m_Increment.Get();
    if (!init || !cond || !step || !st.m_Body || init->m_Kind != Stmt::Kind::Binding || !init->m_MutableBinding ||
        !init->m_Expr || cond->m_Kind != Expr::Kind::Binary || (cond->m_Text != "<" && cond->m_Text != "<=") ||
        cond->m_Args.size() != 2 || step->m_Kind != Stmt::Kind::Assign || !step->m_Place || !step->m_Expr)
    {
        return;
    }
    const auto& name = init->m_Name;
    const auto k_One = [](const Expr& e)
    {
        return e.m_Kind == Expr::Kind::Integer && e.m_Literal == Expr::Literal::Number && e.m_Text == "1";
    };
    const auto k_Named = [&](const Expr& e)
    {
        return e.m_Kind == Expr::Kind::Name && e.m_Text == name;
    };
    // `i += 1` (the checker makes its value `<place> + 1`) or `i = i + 1`.
    const auto& value = *step->m_Expr;
    const bool k_PlusOne = value.m_Kind == Expr::Kind::Binary && value.m_Text == "+" && value.m_Args.size() == 2 &&
                           k_One(*value.m_Args[1]);
    const bool k_StepsOne = step->m_Op == "+="  ? k_One(value) || k_PlusOne
                            : step->m_Op == "=" ? k_PlusOne && k_Named(*value.m_Args[0])
                                                : false;
    if (name.StartsWith('$') || !k_Named(*cond->m_Args[0]) || !k_Named(*step->m_Place) || !k_StepsOne)
    {
        return;
    }
    const auto& start = *init->m_Expr;
    const auto& stop = *cond->m_Args[1];
    const auto k_StartRoot = SimpleBound(start);
    const auto k_StopRoot = SimpleBound(stop);
    if (!k_StartRoot || !k_StopRoot)
    {
        return;
    }
    // D-C264: the range counts in the non-literal bound's type (both literal = i32), so
    // the rewrite keeps `i`'s type only when every non-literal bound already has it.
    const auto& type = init->m_Type;
    if (!type.Integer())
    {
        return;
    }
    const bool k_StartLiteral = k_StartRoot->empty();
    const bool k_StopLiteral = k_StopRoot->empty();
    if (k_StartLiteral && k_StopLiteral
            ? !(type == Type{"i32"})
            : (!k_StartLiteral && !(start.m_Type == type)) || (!k_StopLiteral && !(stop.m_Type == type)))
    {
        return;
    }
    Touched touched;
    touched.Stmt(st.m_Body.Get());
    if (touched.Has(name) || (!k_StopLiteral && (touched.Has(*k_StopRoot) || !BoundIsInvariant(stop, name, touched))))
    {
        return;
    }
    // A bound read through a mutable reference / pointer can change inside any call that
    // is handed the same reference (`bump(p)` with `p.n`), which the names above miss.
    if (!k_StopLiteral)
    {
        const auto* root = BoundRoot(stop);
        if (!root)
        {
            return;
        }
        const auto& rootType = root->m_Type;
        if (rootType.Pointer() ||
            (touched.m_Calls && (rootType.ContainsMutableBorrow() || rootType.ContainsRefStruct())))
        {
            return;
        }
    }
    // The head's parentheses: `(` after `for` (a label comes before it), matching `)` before the body.
    const auto k_Body = st.m_Body->m_Span.m_Start;
    if (k_Body > source.m_Text.size() || st.m_Span.m_Start >= k_Body)
    {
        return;
    }
    Source head;
    head.m_Text = source.m_Text.substr(st.m_Span.m_Start, k_Body - st.m_Span.m_Start);
    std::vector<Token> tokens;
    if (!TryLex(head, tokens))
    {
        return;
    }
    size_t openTok = std::string::npos;
    for (size_t idx = 0; idx < tokens.size(); ++idx)
    {
        if (tokens[idx].m_Kind == Token::Kind::Word && tokens[idx].m_Text == "for")
        {
            if (idx + 1 < tokens.size() && tokens[idx + 1].m_Kind == Token::Kind::Symbol &&
                tokens[idx + 1].m_Text == "(")
            {
                openTok = idx + 1;
            }
            break;
        }
    }
    if (openTok == std::string::npos)
    {
        return;
    }
    size_t depth = 0;
    size_t closeTok = std::string::npos;
    for (size_t idx = openTok; idx < tokens.size(); ++idx)
    {
        if (tokens[idx].m_Kind == Token::Kind::Symbol && tokens[idx].m_Text == "(")
        {
            ++depth;
        }
        else if (tokens[idx].m_Kind == Token::Kind::Symbol && tokens[idx].m_Text == ")" && --depth == 0)
        {
            closeTok = idx;
            break;
        }
    }
    if (closeTok == std::string::npos)
    {
        return;
    }
    const size_t k_Open = st.m_Span.m_Start + tokens[openTok].m_Span.m_Start;
    const size_t k_Close = st.m_Span.m_Start + tokens[closeTok].m_Span.m_Start;
    const auto k_First = TextOf(source, start.m_Span);
    const auto k_Last = TextOf(source, stop.m_Span);
    if (k_First.empty() || k_Last.empty())
    {
        return;
    }
    std::string fix = "(";
    fix.append(name).append(" in ").append(k_First);
    fix.append(cond->m_Text == "<=" ? "..=" : "..").append(k_Last).append(")");
    EmitLint(source, out, "W0920", "counting `for` loop: write `for " + fix + "`", {k_Open, k_Close + 1}, fix);
}

void CheckLossyCastExpr(const Program& program, const Source& source, const SourceIndex& index,
                        const IntegerGuards& integerGuards, const Expr& e, std::vector<Diagnostic>& out)
{
    if (e.m_RedundantCast || e.m_DynInterface != nullptr || e.m_Args.size() != 1)
    {
        return;
    }
    const auto k_Whole = TextOf(source, e.m_Span);
    if (k_Whole.empty() || !ContainsAsKeyword(k_Whole))
    {
        return;
    }
    const Type& src = e.m_Args[0]->m_Type;
    const Type& dst = e.m_Type;
    if (src.m_Form == Type::Form::Parameter || dst.m_Form == Type::Form::Parameter)
    {
        return;
    }
    if ((src.Bits() == 0 && !src.Pointer()) || (dst.Bits() == 0 && !dst.Pointer()))
    {
        return;
    }
    if (dst.Integer() && (ExprFitsInteger(*e.m_Args[0], dst.Bits(), dst.SignedInt()) ||
                          integerGuards.Fits(*e.m_Args[0], dst) || LiteralReprFits(program, *e.m_Args[0], dst)))
    {
        return;
    }
    std::string reason;
    if (src.Integer() && dst.Integer())
    {
        const bool k_Lossless = (src.SignedInt() == dst.SignedInt() && dst.Bits() >= src.Bits()) ||
                                (!src.SignedInt() && dst.SignedInt() && dst.Bits() > src.Bits());
        if (k_Lossless)
        {
            return;
        }
        if (dst.Bits() < src.Bits() && src.SignedInt() != dst.SignedInt())
        {
            reason = "narrowing and sign-changing";
        }
        else if (dst.Bits() < src.Bits())
        {
            reason = "narrowing";
        }
        else
        {
            reason = "sign-changing";
        }
    }
    else if (src.Floating() && dst.Integer())
    {
        reason = "truncating float-to-integer";
    }
    else if (src.Floating() && dst.Floating() && dst.Bits() < src.Bits())
    {
        reason = "narrowing float";
    }
    else if ((src.Pointer() && dst.Integer()) || (src.Integer() && dst.Pointer()))
    {
        reason = "pointer/integer";
    }
    else
    {
        return;
    }
    static constexpr std::initializer_list<std::string_view> k_CastWords = {
        "truncat",      "wrap",        "lossy",      "narrow",   "sign",
        "clamped",      "clamp",       "bounded",    "bounds",   "range",
        "below",        "above",       "at most",    "at least", "never negative",
        "non-negative", "nonnegative", "positive",   "maximum",  "minimum",
        "<=",           ">=",          "< ",         "fits",     "checked",
        "verified",     "invariant",   "guaranteed", "exact",    "known",
        "safe",         "safety",      "bit",        "reinterp", "provenance",
        "ffi",          "abi",         "c_int",      "c_size",   "syscall",
        "win32",        "posix",
    };
    if (HasIntentionalComment(source, index, e.m_Span, "W0925", "lossy_cast", k_CastWords))
    {
        return;
    }
    static constexpr std::string_view k_W0925SuppressionHelp =
        "silence with `// allow(W0925)`, `// allow(lossy_cast)`, `// nolint`, `// lint:ignore`, or a comment "
        "containing one of (word-prefix match): intentional, deliberate, by design, on purpose, expected, truncat, "
        "wrap, lossy, narrow, sign, clamp, clamped, bounded, bounds, range, below, above, at most, at least, never "
        "negative, non-negative, nonnegative, positive, maximum, minimum, <=, >=, < , fits, checked, verified, "
        "invariant, guaranteed, exact, known, safe, safety, bit, reinterp, provenance, ffi, abi, c_int, c_size, "
        "syscall, win32, posix";
    EmitLint(source, out, "W0925",
             reason + " cast `" + DisplayDiagnosticType(program, src) + " as " + DisplayDiagnosticType(program, dst) +
                 "` (" + std::string(k_W0925SuppressionHelp) + ")",
             e.m_Span);
}

void CheckDiscardedErrorExpr(const Program& program, const Unit& unit, const Source& source, const SourceIndex& index,
                             LintTargets& targets, UnitRules& rules, const std::vector<Span>& mergedInactive,
                             const LocalUses& usedSymbols, const Expr& e, Span statement)
{
    if (e.m_Args.empty())
    {
        return;
    }
    Type scrut = e.m_Args[0]->m_Type;
    if (scrut.Reference() && scrut.m_Element)
    {
        scrut = *scrut.m_Element;
    }
    if (scrut.m_Form != Type::Form::Result || !scrut.m_Error || scrut.m_Error->m_Name == "void" || ProjectsResult(e))
    {
        return;
    }
    static constexpr std::initializer_list<std::string_view> k_DiscardErrWords = {
        "ignore",    "ignored",  "discard",  "best-effort", "best effort", "ok to fail",
        "non-fatal", "nonfatal", "fallback", "harmless",    "benign",      "suppress",
        "swallow",   "silent",   "shutdown", "cleanup",     "teardown",
    };
    const auto k_StmtDiverges = [&](auto& self, const Stmt* st) -> bool
    {
        if (!st)
        {
            return false;
        }
        switch (st->m_Kind)
        {
        case Stmt::Kind::Return:
        case Stmt::Kind::Break:
        case Stmt::Kind::Continue:
            return true;
        case Stmt::Kind::Expression:
        case Stmt::Kind::Match:
            return st->m_Expr && (st->m_Expr->m_Terminates ||
                                  AssertionFailure(program, unit, targets, mergedInactive, st->m_Expr.Get()));
        case Stmt::Kind::Block:
            for (const auto& sub : st->m_Statements)
            {
                if (self(self, sub.Get()))
                {
                    return true;
                }
            }
            return false;
        case Stmt::Kind::If:
        case Stmt::Kind::IfLet:
            return self(self, st->m_Body.Get()) && self(self, st->m_Otherwise.Get());
        case Stmt::Kind::Binding:
        case Stmt::Kind::Assign:
        case Stmt::Kind::While:
        case Stmt::Kind::For:
        case Stmt::Kind::Defer:
        case Stmt::Kind::Discard:
        case Stmt::Kind::ConstFor:
            return false;
        }
        return false;
    };
    const auto k_ArmDivergesOrReturnsErr = [&](const MatchArm& arm) -> bool
    {
        if (arm.m_Terminates)
        {
            return true;
        }
        if (arm.m_Expr)
        {
            if (arm.m_Expr->m_Terminates || AssertionFailure(program, unit, targets, mergedInactive, arm.m_Expr.Get()))
            {
                return true;
            }
            if (arm.m_Expr->m_Kind == Expr::Kind::Variant && arm.m_Expr->m_ResultConstructor &&
                (arm.m_Expr->m_Text == ".err" || arm.m_Expr->m_Text == "err"))
            {
                return true;
            }
        }
        return k_StmtDiverges(k_StmtDiverges, arm.m_Body.Get());
    };
    for (const auto& arm : e.m_Arms)
    {
        if (!arm || !arm->m_Positional || (arm->m_Variant != ".err" && arm->m_Variant != "err"))
        {
            continue;
        }
        bool discarded = false;
        if (!arm->m_PayloadPatterns.empty() && arm->m_PayloadPatterns[0] &&
            arm->m_PayloadPatterns[0]->m_Kind == MatchPattern::Kind::Wildcard)
        {
            discarded = true;
        }
        else if (arm->m_PayloadPatterns.empty() && arm->m_Bindings.size() == 1)
        {
            const auto& b = arm->m_Bindings[0];
            if (b == "_" || (b.size() > 1 && b[0] == '_' && arm->m_Symbols.size() == 1 && arm->m_Symbols[0] >= 0 &&
                             !usedSymbols.Contains(arm->m_Symbols[0])))
            {
                discarded = true;
            }
        }
        if (!discarded || k_ArmDivergesOrReturnsErr(*arm))
        {
            continue;
        }
        if (HasArmRationale(source, arm->m_Span) ||
            HasIntentionalComment(source, index, arm->m_Span, "W0928", "discarded_error", k_DiscardErrWords, {},
                                  CommentScope::Arm) ||
            HasIntentionalComment(source, index, e.m_Span, "W0928", "discarded_error", k_DiscardErrWords, {},
                                  CommentScope::Outer))
        {
            continue;
        }
        Diagnostic d;
        d.m_Span = arm->m_Span;
        d.m_Message = "discarded error payload of type `" + DisplayDiagnosticType(program, *scrut.m_Error) +
                      "` without comment explaining why failure is safe to ignore";
        rules.Report(std::move(d), DiagnosticRules::k_UnexplainedErrorDiscard, rules.k_ErrorDiscard, arm->m_Span,
                     statement);
    }
}

void CheckNeedlessDiscardStmt(const Program& program, const Source& source, const SourceIndex& index, UnitRules& rules,
                              const std::vector<Span>& mergedInactive, Function* genericFunction,
                              std::optional<BorrowResults::Storage>& resultStorage, Span currentFnSpan, const Stmt& st)
{
    if (st.m_DestructureEnd || !st.m_Expr || SpanIsInactive(mergedInactive, st.m_Span))
    {
        return;
    }
    const auto k_Whole = TextOf(source, st.m_Span);
    if (!k_Whole.starts_with("discard") || (k_Whole.size() > 7 && WordByte(k_Whole[7])))
    {
        return;
    }
    const Type& type = st.m_Expr->m_Type;
    if (type.m_Name.Empty() || type.ContainsLinear())
    {
        return;
    }
    // Deleting discard can impose a result-free requirement on callers.
    // Query the same storage as borrowing, including associated types, without
    // publishing any obligations. Phantom arguments carry no such duty.
    if (genericFunction && !resultStorage)
    {
        resultStorage.emplace(program, *genericFunction, true,
                              [](uint64_t)
                              {
                              });
    }
    if (resultStorage ? resultStorage->MayStoreResult(type) : type.ContainsResult())
    {
        return;
    }
    // Explicit early destruction (`discard move x`) and borrow/view termination
    // (`discard r`) are intentional lifetime boundaries rather than ignored results.
    if (st.m_Expr->m_Kind == Expr::Kind::Move && (!type.Copyable() || type.NeedsCleanup()))
    {
        return;
    }
    if (st.m_Expr->m_Kind == Expr::Kind::Name && (type.Reference() || type.ContainsBorrow()))
    {
        return;
    }
    static constexpr std::initializer_list<std::string_view> k_NeedlessDiscardWords = {
        "ignore", "ignored", "silent", "suppress", "keep", "placeholder", "todo", "fixme",
    };
    if (PermitsProse(rules.k_Discard) &&
        (HasIntentionalComment(source, index, st.m_Span, "W0938", "needless_discard", k_NeedlessDiscardWords) ||
         HasIntentionalComment(source, index, st.m_Span, "W0928", "needless_discard", k_NeedlessDiscardWords)))
    {
        return;
    }
    const std::string_view k_Text = source.m_Text;
    size_t removeEnd = st.m_Span.m_Start + 7;
    while (removeEnd < st.m_Expr->m_Span.m_Start && removeEnd < k_Text.size() &&
           (k_Text[removeEnd] == ' ' || k_Text[removeEnd] == '\t' || k_Text[removeEnd] == '\r' ||
            k_Text[removeEnd] == '\n'))
    {
        ++removeEnd;
    }
    const auto k_StartsWithKw = [&](std::string_view kw)
    {
        if (removeEnd + kw.size() > k_Text.size())
        {
            return false;
        }
        const auto k_Tail = k_Text.substr(removeEnd);
        return k_Tail.starts_with(kw) && (k_Tail.size() == kw.size() || !WordByte(k_Tail[kw.size()]));
    };
    // `discard if (...) { v } else { w };` places `if` in expression position, where
    // dropping `discard` changes grammar to statement-form `if` and breaks tail values.
    if (k_StartsWithKw("if") || k_StartsWithKw("match"))
    {
        return;
    }
    std::optional<std::string> fix;
    Span span = {st.m_Span.m_Start, st.m_Span.m_Start + 7};
    if (removeEnd == st.m_Expr->m_Span.m_Start)
    {
        span = {st.m_Span.m_Start, removeEnd};
        fix = std::string{};
    }
    std::string msg = type.m_Name == "void" ? "needless `discard` on `void` expression; drop `discard`"
                                            : "needless `discard` on non-result value of type `" +
                                                  DisplayDiagnosticType(program, type) + "`; drop `discard`";
    Diagnostic d;
    d.m_Message = std::move(msg);
    d.m_Span = span;
    d.m_Fix = std::move(fix);
    rules.Report(std::move(d), DiagnosticRules::k_NeedlessDiscard, rules.k_Discard, st.m_Span, currentFnSpan);
}

void CheckRedundantReturnMoveExpr(const Source& source, const SourceIndex& index, UnitRules& rules,
                                  const std::vector<Span>& mergedInactive, Span currentFnSpan, const E& rootExpr,
                                  Span statement)
{
    VisitReturnMoveTargets(
        rootExpr,
        [&](const E& e)
        {
            if (!e || SpanIsInactive(mergedInactive, e->m_Span))
            {
                return;
            }
            if (e->m_Kind != Expr::Kind::Move || e->m_Args.size() != 1 || !e->m_Args[0])
            {
                return;
            }
            const Expr& inner = *e->m_Args[0];
            if (e->m_Span.m_Start >= inner.m_Span.m_Start || e->m_Span.m_End > source.m_Text.size())
            {
                return;
            }
            const auto k_Whole = TextOf(source, e->m_Span);
            if (!k_Whole.starts_with("move") || (k_Whole.size() > 4 && WordByte(k_Whole[4])))
            {
                return;
            }
            if (!inner.m_IsPlace || inner.m_Type.Copyable() || !ReturnMovePlace(inner))
            {
                return;
            }
            const Expr* root = &inner;
            while (root->m_Kind == Expr::Kind::Member && !root->m_Args.empty() && root->m_Args[0])
            {
                root = root->m_Args[0].Get();
            }
            if (root->m_Text.empty() || root->m_Text[0] == '$')
            {
                return;
            }
            static constexpr std::initializer_list<std::string_view> k_RedundantMoveWords = {
                "explicit",
                "keep",
            };
            if (PermitsProse(rules.k_Move) &&
                HasIntentionalComment(source, index, e->m_Span, "W0939", "redundant_return_move", k_RedundantMoveWords))
            {
                return;
            }
            const std::string_view k_Text = source.m_Text;
            size_t removeEnd = e->m_Span.m_Start + 4;
            while (removeEnd < inner.m_Span.m_Start && removeEnd < k_Text.size() &&
                   (k_Text[removeEnd] == ' ' || k_Text[removeEnd] == '\t' || k_Text[removeEnd] == '\r' ||
                    k_Text[removeEnd] == '\n'))
            {
                ++removeEnd;
            }
            std::optional<std::string> fix;
            Span span = {e->m_Span.m_Start, e->m_Span.m_Start + 4};
            if (removeEnd == inner.m_Span.m_Start)
            {
                span = {e->m_Span.m_Start, removeEnd};
                fix = std::string{};
            }
            Diagnostic d;
            d.m_Message = "redundant `move` in return position; the compiler moves this returned value "
                          "automatically";
            d.m_Span = span;
            d.m_Fix = std::move(fix);
            rules.Report(std::move(d), DiagnosticRules::k_RedundantReturnMove, rules.k_Move, statement, currentFnSpan);
        });
}

void CheckReceiverViewFn(const Program& program, const Source& source, const SourceIndex& index, const Function& f,
                         std::vector<Diagnostic>& out)
{
    if (!f.m_PublicSymbol || !f.m_ReceiverViewWritten || !f.m_ExportedReceiverView.m_Active ||
        !f.m_InferredReceiverView.m_Active || f.m_ReceiverViewSpan.m_End <= f.m_ReceiverViewSpan.m_Start)
    {
        return;
    }
    // Only suggest narrowing when the body itself respects the written view.
    for (const auto& used : f.m_InferredReceiverView.m_Entries)
    {
        if (!RvEntryCoveredBy(f.m_ExportedReceiverView, used))
        {
            return;
        }
    }
    bool strictlyWider = false;
    for (const auto& allow : f.m_ExportedReceiverView.m_Entries)
    {
        if (!RvEntryCoveredBy(f.m_InferredReceiverView, allow))
        {
            strictlyWider = true;
            break;
        }
    }
    if (!strictlyWider)
    {
        return;
    }
    static constexpr std::initializer_list<std::string_view> k_ReceiverViewWords = {
        "future", "compat", "reserved", "api", "contract", "interface", "stable", "keep",
    };
    if (HasIntentionalComment(source, index, f.m_ReceiverViewSpan, "W0929", "receiver_view", k_ReceiverViewWords,
                              f.m_Doc) ||
        HasIntentionalComment(source, index, f.m_Span, "W0929", "receiver_view", k_ReceiverViewWords, f.m_Doc))
    {
        return;
    }
    const std::string k_Narrowed = FormatReceiverView(program, f, f.m_InferredReceiverView);
    if (k_Narrowed.empty())
    {
        return;
    }
    EmitLint(source, out, "W0929", "receiver view is wider than needed by method body; narrow to `" + k_Narrowed + "`",
             f.m_ReceiverViewSpan, k_Narrowed);
}

} // namespace Agni
