#include "sema/CheckerInternal.hpp"
#include "sema/check/CallDefaults.hpp"
#include "sema/inference/ExpectedType.hpp"
#include "sema/inference/NumericPolicy.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
auto AssociatedFnForSelf(const Module& module, const Function* current) -> const Function*
{
    if (module.m_LanguageMode != LanguageMode::Beta2026 || !current)
    {
        return nullptr;
    }
    if (current->m_AssociatedSyntax)
    {
        return current;
    }
    if (!current->m_Closure || current->m_Span.m_End <= current->m_Span.m_Start)
    {
        return nullptr;
    }
    const Function* best = nullptr;
    size_t bestLen = std::numeric_limits<size_t>::max();
    for (const auto& candidate : module.m_Functions)
    {
        if (candidate.m_Closure || !candidate.m_AssociatedSyntax)
        {
            continue;
        }
        if (candidate.m_Span.m_Start <= current->m_Span.m_Start && current->m_Span.m_End <= candidate.m_Span.m_End)
        {
            const size_t k_Len = candidate.m_Span.m_End - candidate.m_Span.m_Start;
            if (k_Len < bestLen)
            {
                best = &candidate;
                bestLen = k_Len;
            }
        }
    }
    return best;
}

auto FormatAssociatedName(const std::string& name) -> std::string
{
    std::string out = name;
    for (size_t pos = out.find('.'); pos != std::string::npos; pos = out.find('.', pos + 2))
    {
        out.replace(pos, 1, "::");
    }
    return out;
}

auto FormatBetaTypeName(const Type& type) -> std::string
{
    if (type.m_Form == Type::Form::Parameter && !type.m_Name.Empty())
    {
        const std::string k_Name = type.m_Name.Str();
        return k_Name.find('$') == std::string::npos ? k_Name : std::string{};
    }
    if (type.m_Form != Type::Form::Named || type.m_Name.Empty())
    {
        return {};
    }
    std::string shown = DisplayType(type);
    if (shown.empty() || shown.find('$') != std::string::npos)
    {
        return {};
    }
    return shown;
}

enum class EmptySliceFixState
{
    Available,
    Shadowed,
    MissingImport,
};

auto IsShadowedByModuleSymbol(const Module& module, const Unit& unit, std::string_view name) -> bool
{
    if (unit.m_ImportedSymbols.contains(std::string(name)))
    {
        return true;
    }
    return std::ranges::any_of(module.m_Functions,
                               [&](const auto& f)
                               {
                                   return f.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Constants,
                               [&](const auto& c)
                               {
                                   return c.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Aliases,
                               [&](const auto& a)
                               {
                                   return a.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Structures,
                               [&](const auto& s)
                               {
                                   return s.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Enumerations,
                               [&](const auto& en)
                               {
                                   return en.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Globals,
                               [&](const auto& g)
                               {
                                   return g.m_Name == name;
                               }) ||
           std::ranges::any_of(module.m_Interfaces,
                               [&](const auto& i)
                               {
                                   return i.m_Name == name;
                               });
}

auto SliceEmptyFixState(Program& program, const Unit& unit, bool localShadowed) -> EmptySliceFixState
{
    if (localShadowed || IsShadowedByModuleSymbol(unit.m_Module, unit, "slice"))
    {
        return EmptySliceFixState::Shadowed;
    }
    auto [mod, resolved] = ExactMember(program, unit, "slice", "empty");
    if (!mod)
    {
        return EmptySliceFixState::MissingImport;
    }
    if (mod->m_Name != "std.slice")
    {
        return EmptySliceFixState::Shadowed;
    }
    const bool k_HasPublicEmpty = std::ranges::any_of(mod->m_Functions,
                                                      [&](const Function& f)
                                                      {
                                                          return f.m_Name == resolved && f.m_PublicSymbol;
                                                      });
    return k_HasPublicEmpty ? EmptySliceFixState::Available : EmptySliceFixState::MissingImport;
}

auto BuildEmptySliceDiagnostic(Program& program, const Unit& unit, const Source& source, bool localShadowed, Span span,
                               bool isMutable) -> Diagnostic
{
    if (isMutable)
    {
        return Diagnostic{"E0102",
                          "an array literal requires an expected fixed array type T[N]; an empty mutable slice "
                          "requires mutable backing storage and cannot use 'slice::empty()'",
                          span, source.Locate(span)};
    }
    switch (SliceEmptyFixState(program, unit, localShadowed))
    {
    case EmptySliceFixState::Available:
    {
        Diagnostic diag{"E0102",
                        "an array literal requires an expected fixed array type T[N]; use 'slice::empty()' for an "
                        "empty shared slice",
                        span, source.Locate(span)};
        diag.m_Fix = "slice::empty()";
        diag.m_FixRange = span;
        return diag;
    }
    case EmptySliceFixState::Shadowed:
        return Diagnostic{"E0102",
                          unit.m_ImportPaths.contains("std.slice")
                              ? "an array literal requires an expected fixed array type T[N]; 'slice' is shadowed "
                                "here, so use 'std::slice::empty()' for an empty shared slice"
                              : "an array literal requires an expected fixed array type T[N]; 'slice' is shadowed "
                                "here; import std::slice and use 'std::slice::empty()' for an empty shared slice",
                          span, source.Locate(span)};
    case EmptySliceFixState::MissingImport:
        return Diagnostic{"E0102",
                          "an array literal requires an expected fixed array type T[N]; import std::slice and use "
                          "'slice::empty()' for an empty shared slice",
                          span, source.Locate(span)};
    }
    return Diagnostic{"E0102", "an array literal requires an expected fixed array type T[N]", span,
                      source.Locate(span)};
}
} // namespace

// Every value borrow analysis and lowering track spends its result positions here.
void Checker::Expression(E& e, ExpectedType expected, ExpectedType callbackResult)
{
    ExpressionValue(e, expected, callbackResult);
    if (Aborted())
    {
        return;
    }
    ChargeValueResults(m_Program, m_S, e->m_Type, e->m_Span);
}
void Checker::ExpressionValue(E& e, ExpectedType expected, ExpectedType callbackResult)
{
    if (e->m_Prechecked)
    {
        m_AllowUnsized = false;
        m_AllowIndexWidening = false;
        return;
    }
    if (e->m_Kind == Expr::Kind::Present)
    {
        const Expr* cur = e.Get();
        while (cur && cur->m_Kind == Expr::Kind::Present && cur->m_Args.size() == 1 && cur->m_Args[0])
        {
            cur = cur->m_Args[0].Get();
        }
        if (cur && IsDeferredConstDefaultRef(*cur))
        {
            m_AllowUnsized = false;
            m_AllowIndexWidening = false;
            E* slot = &e;
            while ((*slot)->m_Kind == Expr::Kind::Present && (*slot)->m_Args.size() == 1 && (*slot)->m_Args[0])
            {
                (*slot)->m_IsPlace = false;
                (*slot)->m_MutablePlace = false;
                slot = &(*slot)->m_Args[0];
            }
            ExpressionValue(*slot, (*slot)->m_Type);
            if (Aborted())
            {
                return;
            }
            if (expected && !IsProjectedExpected(*expected))
            {
                Coerce(e, *expected);
            }
            return;
        }
    }
    if (IsDeferredConstDefaultRef(*e))
    {
        m_AllowUnsized = false;
        m_AllowIndexWidening = false;
        const Constant* found = nullptr;
        const std::string_view k_Link = e->m_LinkName.Str();
        constexpr std::string_view k_Prefix = "agni_const_";
        const std::string_view k_Body = k_Link.substr(k_Prefix.size());
        if (const auto k_Sep = k_Body.rfind('$'); k_Sep != std::string_view::npos)
        {
            const std::string_view k_ModName = k_Body.substr(0, k_Sep);
            const std::string k_ConstName(k_Body.substr(k_Sep + 1));
            for (const auto& u : m_Program.m_Units)
            {
                if (u->m_Module.m_Name != k_ModName)
                {
                    continue;
                }
                if (const Constant* c = LookupConstantOrAbort(u->m_Module, k_ConstName); c && c->m_LinkName == k_Link)
                {
                    found = c;
                    NoteConstModuleUse(&u->m_Module);
                }
                break;
            }
        }
        if (!found)
        {
            for (const auto& u : m_Program.m_Units)
            {
                for (const auto& c : u->m_Module.m_Constants)
                {
                    if (c.m_LinkName == k_Link)
                    {
                        found = &c;
                        NoteConstModuleUse(&u->m_Module);
                        break;
                    }
                }
                if (found)
                {
                    break;
                }
            }
        }
        if (!found)
        {
            FailNonthrowing(m_S, "E0102", "parameter default constant '" + e->m_Text + "' is unavailable", e->m_Span);
            return;
        }
        if (found->m_Poisoned)
        {
            RecordPoisoned();
            return;
        }
        if (!found->m_Expr)
        {
            FailNonthrowing(m_S, "E0102", "constant '" + e->m_Text + "' is not a supported parameter default value",
                            e->m_Span);
            return;
        }
        if (StaticViewLiteral(*found))
        {
            ViewConstantUse(*e, *found);
            return;
        }
        if (CompositeConstant(*found))
        {
            e = CompositeUse(*found->m_Expr, e->m_Span);
            e->m_IsPlace = false;
            e->m_MutablePlace = false;
            return;
        }
        if (found->m_Expr->m_Constant || found->m_Expr->m_FloatingConstant)
        {
            e = CloneConstant(*found->m_Expr, e->m_Span);
            e->m_IsPlace = false;
            e->m_MutablePlace = false;
            return;
        }
        FailNonthrowing(m_S, "E0102", "constant '" + e->m_Text + "' is not a supported parameter default value",
                        e->m_Span);
        return;
    }
    const bool k_IndexWidening = m_AllowIndexWidening;
    m_AllowIndexWidening = false;
    if ((e->m_Kind == Expr::Kind::MethodCall || e->m_Kind == Expr::Kind::Call) && !e->m_Args.empty() &&
        InterpolationHandler(e))
    {
        if (Aborted())
        {
            return;
        }
        ExpressionValue(e, expected);
        return;
    }
    if (Aborted())
    {
        return;
    }
    InvalidateHint(e.Get());
    const bool k_UnsizedAllowed = m_AllowUnsized;
    m_AllowUnsized = false;
    ValidateQualification(e);
    if (Aborted())
    {
        return;
    }
    ExpandName(e);
    const Type* constructorContext = expected && !IsProjectedExpected(*expected) ? &*expected : nullptr;
    while (constructorContext && constructorContext->m_Form == Type::Form::Optional)
    {
        constructorContext = constructorContext->m_Element.get();
    }
    if (e->m_Kind == Expr::Kind::Call && (e->m_Text == "ok" || e->m_Text == "err") &&
        (!m_Functions.contains(e->m_Text) || (constructorContext && constructorContext->m_Form == Type::Form::Result)))
    {
        if (!constructorContext || constructorContext->m_Form != Type::Form::Result)
        {
            FailNonthrowing(m_S, "E0102", "ok/err constructors require an expected Result<T, E> type", e->m_Span);
            return;
        }
        const bool k_Ok = e->m_Text == "ok";
        const size_t k_Count = k_Ok && constructorContext->m_Element->m_Name == "void" ? 0 : 1;
        if (e->m_Args.size() != k_Count)
        {
            FailNonthrowing(m_S, "E0102", "incorrect result constructor payload count", e->m_Span);
            return;
        }
        e->m_Kind = Expr::Kind::Variant;
        e->m_Text = k_Ok ? ".ok" : ".err";
        e->m_FieldNames.assign(k_Count, "payload");
        e->m_ResultConstructor = true;
    }
    // An expected `E?` wraps below: the constant is checked against E there (HX1.5).
    if ((e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Variant && e->m_Args.empty())) &&
        (!expected || expected->m_Form != Type::Form::Optional) && CEnumConstant(e, expected))
    {
        if (Aborted())
        {
            return;
        }
        // R6a.7 slice 3: `Status.ok` / `.ok` against an expected c enum
        if (expected)
        {
            Coerce(e, *expected);
        }
        return;
    }
    if (Aborted())
    {
        return;
    }
    const Enumeration* declaredVariant = e->m_Kind == Expr::Kind::Initializer ? BareGenericVariant(*e) : nullptr;
    if (declaredVariant)
    {
        e->m_Kind = Expr::Kind::Variant; // D485: the Variant case infers or takes `expected`
    }
    else if (e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Initializer)
    {
        auto resolved = VariantNamed(e->m_Text, e->m_Span, expected, e.Get());
        if (Aborted())
        {
            return;
        }
        if (resolved)
        {
            declaredVariant = resolved->first;
            e->m_Kind = Expr::Kind::Variant;
        }
    }
    // Presence is contextual: a fresh/copyable payload can initialize its optional type.
    // Existing optionals retain their identity rather than being silently unwrapped or widened.
    if (expected && expected->m_Form == Type::Form::Optional && e->m_Kind != Expr::Kind::Null &&
        e->m_Kind != Expr::Kind::Match)
    {
        auto natural = Hint(e);
        if (Aborted())
        {
            return;
        }
        const bool k_BareParam = !natural && ReturnsBareParameter(e);
        if (Aborted())
        {
            return;
        }
        if ((!natural && !k_BareParam) || (natural && natural->m_Form != Type::Form::Optional) ||
            (natural && *natural == *expected->m_Element))
        {
            Expression(e, *expected->m_Element);
            if (Aborted())
            {
                return;
            }
            auto present = MakeExpr();
            present->m_Kind = Expr::Kind::Present;
            present->m_Span = e->m_Span;
            present->m_Type = *expected;
            present->m_Args.push_back(std::move(e));
            e = std::move(present);
            return;
        }
    }
    switch (e->m_Kind)
    {
    case Expr::Kind::Await:
    {
        if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && expected && e->m_Args[0] &&
            (e->m_Args[0]->m_Kind == Expr::Kind::Call || e->m_Args[0]->m_Kind == Expr::Kind::MethodCall))
        {
            if (!m_CurrentFunction || !m_CurrentFunction->m_AsyncFunction)
            {
                FailNonthrowing(m_S, "E0920",
                                "`await` is allowed only in an `async fn`; a sync caller runs the operation "
                                "with an executor (`task::block_on(op)`)",
                                e->m_Span);
                return;
            }
            const bool k_SavedAllowAl = m_AllowAsyncLetAwait;
            const struct AllowGuard
            {
                bool& m_Flag;
                bool m_Saved;
                ~AllowGuard()
                {
                    m_Flag = m_Saved;
                }
            } k_AllowGuard{m_AllowAsyncLetAwait, k_SavedAllowAl};
            m_AllowAsyncLetAwait = false;
            Expression(e->m_Args[0], MakeAwaitExpected(*expected));
            m_AllowAsyncLetAwait = k_SavedAllowAl;
            if (Aborted())
            {
                return;
            }
            ResolveOperation(e->m_Args[0]->m_Type, e->m_Span, e->m_Args[0]->m_Span, "await", e->m_Type, e->m_LinkName,
                             e->m_InstanceCall);
            break;
        }
        AwaitExpression(e);
        break;
    }
    case Expr::Kind::Try:
    {
        if (m_DeferDepth > 0)
        {
            FailNonthrowing(m_S, "E0303", "`try` cannot leave a `defer`", e->m_Span);
            return;
        }
        const bool k_ResultOnlyForm =
            (e->m_Args[0] && e->m_Args[0]->m_Kind == Expr::Kind::New) || e->m_Text == "$return";
        if (m_Result.m_Form == Type::Form::Optional && !k_ResultOnlyForm)
        {
            if (e->m_Args[0]->m_Kind == Expr::Kind::Null)
            {
                RejectTry(DiagnosticRules::k_TryOperand, *e, "try on bare `null` has no payload type",
                          "Use `return null;` directly or propagate a typed optional.", e->m_Args[0].Get());
                return;
            }
            if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && expected && e->m_Args[0] &&
                (e->m_Args[0]->m_Kind == Expr::Kind::Call || e->m_Args[0]->m_Kind == Expr::Kind::MethodCall ||
                 e->m_Args[0]->m_Kind == Expr::Kind::Await))
            {
                Expression(e->m_Args[0], MakeTryOptionalExpected(*expected));
            }
            else
            {
                Expression(e->m_Args[0]);
            }
            if (Aborted())
            {
                return;
            }
            if (e->m_Args[0]->m_Kind == Expr::Kind::Present && !e->m_Args[0]->m_Args.empty())
            {
                RejectTry(DiagnosticRules::k_TryOperand, *e,
                          "try in an optional-returning function requires a genuine optional operand, found '" +
                              DisplayType(e->m_Args[0]->m_Args[0]->m_Type) + "'",
                          "Use the value directly without `try`.", e->m_Args[0].Get());
                return;
            }
            const Type& opType = e->m_Args[0]->m_Type;
            if (opType.m_Form == Type::Form::Result)
            {
                RejectTry(DiagnosticRules::k_TryOperand, *e,
                          "try cannot propagate a Result error in a function returning an optional",
                          "Handle the Result locally or change the enclosing function to return a compatible Result.",
                          e->m_Args[0].Get());
                return;
            }
            if (opType.Reference() && opType.m_Element && opType.m_Element->m_Form == Type::Form::Optional)
            {
                RejectTry(DiagnosticRules::k_TryOperand, *e,
                          "try cannot propagate from a reference to optional storage ('" + DisplayType(opType) + "')",
                          "Inspect the optional in place with borrowed `if let value = ...`.", e->m_Args[0].Get());
                return;
            }
            if (opType.m_Form != Type::Form::Optional)
            {
                RejectTry(DiagnosticRules::k_TryOperand, *e,
                          "try in an optional-returning function requires an optional operand, found '" +
                              DisplayType(opType) + "'",
                          "Use the value directly or pass an optional expression.", e->m_Args[0].Get());
                return;
            }
            e->m_Wrap = -1;
            e->m_Type = *opType.m_Element;
            break;
        }
        if (m_Result.m_Form != Type::Form::Result)
        {
            if (!k_ResultOnlyForm && e->m_Args[0])
            {
                auto opHint = Hint(e->m_Args[0]);
                if (Aborted())
                {
                    return;
                }
                if (opHint && opHint->m_Form == Type::Form::Optional)
                {
                    RejectTry(DiagnosticRules::k_TryContract, *e,
                              "propagating an absent value with try requires an optional return type",
                              "Handle absence locally with `??` or `if let`, or return an optional.");
                    return;
                }
            }
            RejectTry(DiagnosticRules::k_TryContract, *e,
                      "try requires an enclosing fallible function with the same error type",
                      "Handle the result locally or review the enclosing failure contract.");
            return;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Call && (e->m_Args[0]->m_Text == "ok" || e->m_Args[0]->m_Text == "err"))
        {
            auto target = Type::Result(expected.ValueOr(*m_Result.m_Element), *m_Result.m_Error);
            target = ResolveType(m_Program, m_Unit, target, e->m_Span);
            if (Aborted())
            {
                return;
            }
            Expression(e->m_Args[0], target);
        }
        else if (e->m_Args[0]->m_Kind == Expr::Kind::New)
        {
            // RF1.l (spec 6): `try new T { .. }` = the fallible `new`, whose operand is
            // `own T fails AllocError` (out of memory -> `AllocError.out_of_memory`).
            e->m_Args[0]->m_Text = "try";
            Expression(e->m_Args[0]);
        }
        else if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && expected && e->m_Args[0] &&
                 (e->m_Args[0]->m_Kind == Expr::Kind::Call || e->m_Args[0]->m_Kind == Expr::Kind::MethodCall ||
                  e->m_Args[0]->m_Kind == Expr::Kind::Await))
        {
            Expression(e->m_Args[0], MakeTryExpected(*expected));
        }
        else
        {
            Expression(e->m_Args[0]);
        }
        if (Aborted())
        {
            return;
        }
        if (e->m_Args[0]->m_Type.m_Form != Type::Form::Result)
        {
            if (e->m_Args[0]->m_Type.m_Form == Type::Form::Optional)
            {
                const bool k_OptionalSuccess = m_Result.m_Element && m_Result.m_Element->m_Form == Type::Form::Optional;
                RejectTry(DiagnosticRules::k_TryOperand, *e,
                          "try cannot propagate an optional in a fallible function returning a Result",
                          k_OptionalSuccess
                              ? "Handle absence explicitly with `?? return ok(null)` or convert it with `ok_or(...)`."
                              : "Handle absence locally or convert it to an error with `ok_or(...)`.",
                          e->m_Args[0].Get());
                return;
            }
            RejectTry(DiagnosticRules::k_TryOperand, *e, "try requires exactly the enclosing function's error type",
                      "Use the value directly. Only a Result can propagate a failure.", e->m_Args[0].Get());
            return;
        }
        if (e->m_Text == "$return")
        {
            // wrap_return inserts this try even for a void success payload.
            MoveReturnValue(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
        }
        e->m_Wrap = -1;
        if (*e->m_Args[0]->m_Type.m_Error != *m_Result.m_Error)
        {
            e->m_Wrap = WrapVariant(*m_Result.m_Error, *e->m_Args[0]->m_Type.m_Error, e->m_Span);
            if (Aborted())
            {
                return;
            }
            if (e->m_Wrap < 0)
            {
                RejectTry(DiagnosticRules::k_TryMismatch, *e,
                          "try requires the enclosing function's error type or an error enum "
                          "variant that wraps it",
                          "Handle the error locally or review whether the enclosing error "
                          "should have an explicit `wraps` variant.",
                          e->m_Args[0].Get());
                return;
            }
        }
        e->m_Type = *e->m_Args[0]->m_Type.m_Element;
        break;
    }
    case Expr::Kind::Match:
        CheckMatch(*e, expected, false);
        break;
    case Expr::Kind::ArrayLiteral:
    {
        if (expected && expected->Simd())
        {
            // H7.3 (spec SIMD rule 2): `let v: f32x4 = [1.0, 2.0, 3.0, 4.0];`, one value
            // per lane.
            if (e->m_Args.size() != expected->m_Length)
            {
                FailNonthrowing(m_S, "E0102",
                                "Simd literal has " + std::to_string(e->m_Args.size()) + " lanes; expected " +
                                    std::to_string(expected->m_Length),
                                e->m_Span);
                return;
            }
            for (auto& element : e->m_Args)
            {
                Expression(element, *expected->m_Element);
                if (Aborted())
                {
                    return;
                }
            }
            e->m_Type = *expected;
            break;
        }
        if (!expected || expected->m_Form != Type::Form::Array || expected->m_Length == Type::k_Unsized)
        {
            if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && !expected && !e->m_Args.empty())
            {
                std::optional<Type> elemType;
                bool allNumeric = true;
                bool anyFloat = false;
                for (const auto& item : e->m_Args)
                {
                    if (!item)
                    {
                        allNumeric = false;
                        continue;
                    }
                    if (const auto k_Cat = LiteralCategory(*item))
                    {
                        if (*k_Cat == NumericCategory::Float)
                        {
                            anyFloat = true;
                        }
                        continue;
                    }
                    allNumeric = false;
                    // FR-518: infer tuple element type for unannotated tuple array literals
                    // such as `for ((a, b) in [(1, 2), (3, 4)])`.
                    if (item->m_Kind == Expr::Kind::Initializer && item->m_Text == "$tuple" && !item->m_Args.empty())
                    {
                        std::vector<Type> tupleElems;
                        tupleElems.reserve(item->m_Args.size());
                        bool tupleOk = true;
                        for (const auto& te : item->m_Args)
                        {
                            if (!te)
                            {
                                tupleOk = false;
                                break;
                            }
                            if (const auto k_TCat = LiteralCategory(*te))
                            {
                                tupleElems.push_back(*k_TCat == NumericCategory::Float ? DefaultFloatType()
                                                                                       : DefaultIntType());
                                continue;
                            }
                            if (IsDeferrableInferenceExpr(*te))
                            {
                                tupleOk = false;
                                break;
                            }
                            std::optional<Type> th;
                            {
                                const PeerHintScope k_Scope(m_InferHint);
                                th = Hint(te);
                            }
                            if (Aborted())
                            {
                                return;
                            }
                            if (!th || th->m_Name == "void")
                            {
                                tupleOk = false;
                                break;
                            }
                            tupleElems.push_back(std::move(*th));
                        }
                        if (tupleOk)
                        {
                            elemType = MakeTuple(m_Program, &m_Unit, std::move(tupleElems), item->m_Span);
                            if (Aborted())
                            {
                                return;
                            }
                            break;
                        }
                    }
                    if (IsDeferrableInferenceExpr(*item))
                    {
                        continue;
                    }
                    std::optional<Type> h;
                    {
                        const PeerHintScope k_Scope(m_InferHint);
                        h = Hint(item);
                    }
                    if (Aborted())
                    {
                        return;
                    }
                    if (h)
                    {
                        elemType = std::move(h);
                        break;
                    }
                }
                if (!elemType && allNumeric)
                {
                    elemType = anyFloat ? DefaultFloatType() : DefaultIntType();
                }
                if (elemType)
                {
                    for (auto& element : e->m_Args)
                    {
                        Expression(element, *elemType);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                    e->m_Type = Type::Array(*elemType, e->m_Args.size());
                    break;
                }
            }
            if (e->m_Args.empty() && expected)
            {
                const Type* sliceExpected = &PeelProjectedExpected(*expected);
                while (sliceExpected->m_Form == Type::Form::Optional && sliceExpected->m_Element)
                {
                    sliceExpected = sliceExpected->m_Element.get();
                }
                if (sliceExpected->Slice() ||
                    (sliceExpected->m_Form == Type::Form::Array && sliceExpected->m_Length == Type::k_Unsized))
                {
                    const bool k_IsMutable = sliceExpected->m_Form == Type::Form::MutableReference;
                    RecordStop(m_S, BuildEmptySliceDiagnostic(m_Program, m_Unit, m_S, m_Scopes.HasLocalRoot("slice"),
                                                              e->m_Span, k_IsMutable));
                    return;
                }
            }
            FailNonthrowing(m_S, "E0102", "an array literal requires an expected fixed array type T[N]", e->m_Span);
            return;
        }
        if (expected->m_LengthExpr || e->m_Args.size() != expected->m_Length)
        {
            FailNonthrowing(
                m_S, "E0102",
                "array literal has " + std::to_string(e->m_Args.size()) + " elements; expected " +
                    (expected->m_LengthExpr ? expected->m_LengthText.Str() : std::to_string(expected->m_Length)),
                e->m_Span);
            return;
        }
        for (auto& element : e->m_Args)
        {
            Expression(element, *expected->m_Element);
            if (Aborted())
            {
                return;
            }
        }
        e->m_Type = *expected;
        break;
    }
    case Expr::Kind::ArrayRepeat:
    {
        if (!expected || expected->m_Form != Type::Form::Array || expected->m_Length == Type::k_Unsized)
        {
            FailNonthrowing(m_S, "E0102", "a repeat literal requires an expected fixed array type T[N]", e->m_Span);
            return;
        }
        const LocalNames k_Locals = LocalBindingNames(m_Scopes);
        const PlaceholderScope k_PlaceholderScope;
        LengthFold count = [&]
        {
            const AstArenaPauseGuard k_Pause;
            return FoldLengthNode(m_Program, m_Unit, *e->m_Count, &k_Locals);
        }();
        if (Aborted())
        {
            return;
        }
        if (count.m_Expr)
        {
            const std::string k_GotText = CanonicalLengthText(*count.m_Expr);
            if (!expected->m_LengthExpr || k_GotText != expected->m_LengthText)
            {
                FailNonthrowing(
                    m_S, "E0102",
                    "repeat literal has length '" + k_GotText + "'; expected " +
                        (expected->m_LengthExpr ? expected->m_LengthText.Str() : std::to_string(expected->m_Length)),
                    e->m_Count->m_Span);
                return;
            }
            e->m_Count = ToSharedExpr(std::move(count.m_Expr));
        }
        else
        {
            if (count.m_Value > Wide{INT64_MAX})
            {
                FailNonthrowing(m_S, "E0002", "array length exceeds 2^63 - 1 elements (64-bit signed index)",
                                e->m_Count->m_Span);
                return;
            }
            if (expected->m_LengthExpr || static_cast<uint64_t>(count.m_Value) != expected->m_Length)
            {
                FailNonthrowing(
                    m_S, "E0102",
                    "repeat literal has " + std::to_string(static_cast<uint64_t>(count.m_Value)) +
                        " elements; expected " +
                        (expected->m_LengthExpr ? expected->m_LengthText.Str() : std::to_string(expected->m_Length)),
                    e->m_Count->m_Span);
                return;
            }
        }
        // DF.1a: `[null; N]` fills each slot with a fresh `null` (no value is copied).
        if (!expected->m_Element->Copyable() && !(m_RepeatInStaticOrConst && !expected->m_Element->NeedsCleanup()) &&
            (expected->m_Element->m_Form != Type::Form::Optional || e->m_Args[0]->m_Kind != Expr::Kind::Null))
        {
            FailNonthrowing(m_S, "E0102", "a repeat literal requires a copyable element type or the constant `null`",
                            e->m_Span);
            return;
        }
        Expression(e->m_Args[0], *expected->m_Element);
        if (Aborted())
        {
            return;
        }
        e->m_Type = *expected;
        break;
    }
    case Expr::Kind::Index:
    {
        if (e->m_RangeIndex)
        {
            Subslice(e, expected);
            break;
        }
        if (IndexOperator(e, expected))
        {
            break; // c7 slice 4: `*a.index(i)` on a user type
        }
        if (Aborted())
        {
            return;
        }
        {
            const PlaceMark k_Base{m_PlaceOperands, e->m_Args[0].Get()};
            ArrayBase(e->m_Args[0]);
        }
        if (Aborted())
        {
            return;
        }
        CheckIndexOperand(e->m_Args[1]);
        if (Aborted())
        {
            return;
        }
        const auto& base = e->m_Args[0]->m_Type;
        if (e->m_Args[1]->m_Constant && !base.m_LengthExpr && base.m_Length != Type::k_Unsized &&
            *e->m_Args[1]->m_Constant >= static_cast<Wide>(base.m_Length))
        {
            FailNonthrowing(m_S, "E0501", "constant index is out of bounds for " + base.m_Name, e->m_Args[1]->m_Span);
            return;
        }
        e->m_Type = *base.m_Element;
        if (e->m_Args[0]->m_PackedAlign != 0)
        {
            // H3.2a: an element of an array field of a packed record.
            const uint64_t k_Natural = NaturalAlignment(e->m_Type);
            e->m_PackedAlign = e->m_Args[0]->m_PackedAlign < k_Natural ? e->m_Args[0]->m_PackedAlign : 0;
        }
        e->m_IsPlace = true;
        e->m_MutablePlace = e->m_Args[0]->m_MutablePlace;
        RawValueCheck(*e);
        break;
    }
    case Expr::Kind::Length:
        std::fputs("internal error: length expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Subslice:
        std::fputs("internal error: slice expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Variant:
    {
        if (e->m_UpdateBase)
        {
            FailNonthrowing(m_S, "E0102", "copy update '..base' is not supported on enum variants",
                            e->m_UpdateBaseSpan.m_End > e->m_UpdateBaseSpan.m_Start ? e->m_UpdateBaseSpan : e->m_Span);
            return;
        }
        if (expected && e->m_Args.empty() && FlagLiteral(e, *expected))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (expected && expected->m_Form == Type::Form::Result && !e->m_ResultConstructor)
        {
            RejectMismatch(e, *expected, "results are constructed with ok(...) or err(...)", true, declaredVariant);
            return;
        }
        std::vector<bool> checked;
        std::optional<Type> instance = expected;
        if (auto inferred = InferLiteral(e, expected, checked))
        {
            instance = std::move(inferred); // D485: `Opt.some { v: 3 as u8 }`
        }
        if (Aborted())
        {
            return;
        }
        auto variant = VariantNamed(e->m_Text, e->m_Span, instance, e.Get());
        if (Aborted())
        {
            return;
        }
        if (!variant)
        {
            FailNonthrowing(m_S, "E0102", "unknown enum constructor", e->m_Span);
            return;
        }
        e->m_Type = variant->first->m_Type;
        e->m_Symbol = static_cast<int>(variant->second);
        {
            const Enumeration& base = variant->first->m_InstanceOf ? *variant->first->m_InstanceOf : *variant->first;
            if (!e->m_Text.starts_with('.'))
            {
                if (const auto k_Info = FindDeprecation(base.m_Annotations))
                {
                    EmitDeprecationWarning(m_Program, m_Unit, m_S, e->m_Span, base.m_Name, *k_Info, &base);
                }
            }
            WarnVariantDeprecated(m_Program, m_Unit, m_S, *variant->first, variant->second, e->m_Span);
        }
        m_Links.IndexVariant(e->m_Text, e->m_Span, *variant->first, variant->second);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->m_Args.size(); ++i)
        {
            auto [field, index] =
                VariantField(*variant->first, variant->second, e->m_FieldNames[i], e->m_Args[i]->m_Span);
            if (Aborted() || !field)
            {
                return;
            }
            if (!seen.insert(index).second)
            {
                FailNonthrowing(m_S, "E0101", "duplicate enum initializer field", e->m_Args[i]->m_Span);
                return;
            }
            e->m_FieldIndices.push_back(index);
            if (i < checked.size() && checked[i])
            {
                Coerce(e->m_Args[i], field->m_Type);
            }
            else
            {
                Expression(e->m_Args[i], field->m_Type);
            }
            if (Aborted())
            {
                return;
            }
        }
        if (seen.size() != variant->first->m_Variants[variant->second].m_Fields.size())
        {
            FailNonthrowing(m_S, "E0103", "missing required enum payload field", e->m_Span);
            return;
        }
        break;
    }
    case Expr::Kind::New:
    {
        const bool k_Fallible = e->m_Text == "try";
        if (e->m_Args[0]->m_Kind == Expr::Kind::Name && e->m_Args[0]->m_Text.starts_with("$closure"))
        {
            if (k_Fallible)
            {
                FailNonthrowing(m_S, "E0901", "`try new` of a closure is not supported yet", e->m_Span);
                return;
            }
            BoxedClosure(e, expected, callbackResult);
            break;
        }
        ValidateQualification(e->m_Args[0]); // `new Pair<T> { .. }`: E0901 (R4c c1)
        if (Aborted())
        {
            return;
        }
        auto type = LiteralType(*e->m_Args[0], {});
        if (Aborted())
        {
            return;
        }
        Expression(e->m_Args[0], type);
        if (Aborted())
        {
            return;
        }
        // R4b b6 (spec 6): a ref struct's loans are scoped; never heap storage.
        if (e->m_Args[0]->m_Type.ContainsRefStruct())
        {
            auto diagnostic =
                DiagnosticRules::Error(m_S, DiagnosticRules::k_StorageBoxedRefStruct, e->m_Span,
                                       "a ref struct cannot be placed in owned storage (`new`)" +
                                           BorrowedInstanceNote(m_Program, e->m_Args[0]->m_Type),
                                       "allocate", "Store an owned value and borrow it locally when needed.");
            if (diagnostic.m_Facts && e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
                e->m_Args[0]->m_Span.m_End <= m_S.m_Text.size())
            {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", m_S.Locate(e->m_Args[0]->m_Span), "this value carries a borrow"});
            }
            RecordStop(m_S, std::move(diagnostic));
            return;
        }
        // DF.4a (D-C319): an owner drops its payload, so a linear one could only leak.
        if (e->m_Args[0]->m_Type.ContainsLinear())
        {
            std::string message = "a linear value cannot be placed in owned storage (`new`)";
            message += LinearConsumeHint(m_Program, e->m_Args[0]->m_Type);
            auto diagnostic =
                DiagnosticRules::Error(m_S, DiagnosticRules::k_LinearStorage, e->m_Span, std::move(message), "allocate",
                                       "Keep this value outside owned storage and consume it explicitly.");
            if (diagnostic.m_Facts && e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
                e->m_Args[0]->m_Span.m_End <= m_S.m_Text.size())
            {
                diagnostic.m_Facts->m_Origin.push_back(
                    {"expression", m_S.Locate(e->m_Args[0]->m_Span), "this value carries a linear obligation"});
            }
            RecordStop(m_S, std::move(diagnostic));
            return;
        }
        // R5.1a: `new` allocates at the payload's alignment (no over-alignment refusal).
        e->m_Type = Type::Compose(Type::Form::Owner, std::move(type));
        if (k_Fallible)
        {
            // args[1] = the `AllocError.out_of_memory` value the failure path returns.
            const auto* allocError = m_Program.LangEnum(LangItem::AllocError);
            if (!allocError)
            {
                RejectTry(DiagnosticRules::k_TryAllocation, *e,
                          "`try new` fails `AllocError`: `import std::memory::AllocError;`",
                          "Import std::memory::AllocError and check the enclosing failure contract.");
                return;
            }
            const Type k_Error = allocError->m_Type;
            auto failure = MakeExpr();
            failure->m_Kind = Expr::Kind::Variant;
            failure->m_Text = ".out_of_memory";
            failure->m_Span = e->m_Span;
            e->m_Args.push_back(std::move(failure));
            Expression(e->m_Args[1], k_Error);
            if (Aborted())
            {
                return;
            }
            e->m_Type = Type::Result(std::move(e->m_Type), k_Error);
        }
        break;
    }
    case Expr::Kind::PlaceValue:
        break;
    case Expr::Kind::Temporary:
        std::fputs("internal error: a receiver temporary was checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Borrow:
        if (e->m_ParamsPack)
        {
            ParamsPack(e, expected);
            break;
        }
        if (e->m_Args[0]->m_Kind == Expr::Kind::Index && e->m_Args[0]->m_RangeIndex)
        {
            // L1 (D632): `&xs[a..b]` / `&mut xs[a..b]` is the view itself (`Slice` /
            // `SliceMut`), not a borrow of one.
            auto view = std::move(e->m_Args[0]);
            view->m_Span = e->m_Span;
            const int k_Access = e->m_Text == "&mut" ? 1 : 0;
            e = std::move(view);
            Subslice(e, expected, k_Access);
            break;
        }
        {
            const Type* borrowExpected = expected ? &PeelProjectedExpected(*expected) : nullptr;
            while (borrowExpected && borrowExpected->m_Form == Type::Form::Optional && borrowExpected->m_Element)
            {
                borrowExpected = borrowExpected->m_Element.get();
            }
            if (borrowExpected && borrowExpected->Slice() && e->m_Args[0]->m_Kind == Expr::Kind::ArrayLiteral &&
                e->m_Args[0]->m_Args.empty())
            {
                const bool k_IsMutable = e->m_Text == "&mut" || borrowExpected->m_Form == Type::Form::MutableReference;
                RecordStop(m_S, BuildEmptySliceDiagnostic(m_Program, m_Unit, m_S, m_Scopes.HasLocalRoot("slice"),
                                                          e->m_Span, k_IsMutable));
                return;
            }
        }
        m_AllowUnsized = true;
        {
            const PlaceMark k_Operand{m_PlaceOperands, e->m_Args[0].Get()};
            const BorrowRoot k_Borrow(m_BorrowedRoot, e->m_Args[0].Get());
            const auto& opKind = e->m_Args[0]->m_Kind;
            std::optional<Type> operandExpected;
            const Type* borrowExpected = expected ? &PeelProjectedExpected(*expected) : nullptr;
            while (borrowExpected && borrowExpected->m_Form == Type::Form::Optional && borrowExpected->m_Element)
            {
                borrowExpected = borrowExpected->m_Element.get();
            }
            if (e->m_Text == "&" && borrowExpected && borrowExpected->m_Form == Type::Form::SharedReference &&
                borrowExpected->m_Element && !borrowExpected->Slice() &&
                (opKind == Expr::Kind::Integer || opKind == Expr::Kind::Float || opKind == Expr::Kind::Boolean ||
                 opKind == Expr::Kind::Null || opKind == Expr::Kind::Variant || opKind == Expr::Kind::Initializer ||
                 opKind == Expr::Kind::ArrayLiteral || opKind == Expr::Kind::ArrayRepeat ||
                 opKind == Expr::Kind::Unary || (opKind == Expr::Kind::Call && e->m_Args[0]->m_ContextualCall)))
            {
                operandExpected = *borrowExpected->m_Element;
            }
            // A borrowed pointer or interface gives a concrete signature.
            // Otherwise keep the immediate generic bound's result, if any.
            if (expected && expected->Reference() && expected->m_Element && expected->m_Element->SignatureLeaf())
            {
                callbackResult = expected->m_Element.get();
            }
            Expression(e->m_Args[0], operandExpected, callbackResult);
        }
        m_AllowUnsized = false;
        if (Aborted())
        {
            return;
        }
        // A fat closure owner has no addressable Fn payload. Leave the borrow on
        // the owner for fn_interface_coercion, even when the signatures match.
        if (expected && expected->Reference() && e->m_Args[0]->m_Type.m_Form == Type::Form::Owner &&
            !IsOwnedInterfaceType(e->m_Args[0]->m_Type) && *expected->m_Element == *e->m_Args[0]->m_Type.m_Element)
        {
            DereferenceOne(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
        }
        if (!e->m_Args[0]->m_IsPlace)
        {
            if (e->m_Text == "&" && e->m_Args[0]->m_Type.m_Name != "void" && e->m_Args[0]->m_Type.m_Name != "never")
            {
                // DF.6b e8 (D-DF3): `&expr` on a value expression binds a statement temporary.
                auto temporary = MakeExpr();
                temporary->m_Kind = Expr::Kind::Temporary;
                temporary->m_Span = e->m_Args[0]->m_Span;
                temporary->m_Type = e->m_Args[0]->m_Type;
                temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
                if (Aborted() || temporary->m_Symbol < 0)
                {
                    return;
                }
                temporary->m_IsPlace = true;
                temporary->m_Args.push_back(std::move(e->m_Args[0]));
                e->m_Args[0] = std::move(temporary);
            }
            else
            {
                FailNonthrowing(m_S, "E0106", "a borrow requires an addressable place", e->m_Span);
                return;
            }
        }
        if (ForeignRoot(*e->m_Args[0]) >= 0)
        {
            // Spec 14: no safe reference to foreign storage (its lifetime, aliasing and
            // synchronization are the C side's); a raw address is the explicit form.
            FailNonthrowing(m_S, "E0601",
                            "a safe reference to C storage cannot be formed; take `&raw` / "
                            "`&raw mut` in an `unsafe { }` block",
                            e->m_Span);
            return;
        }
        if (e->m_Text == "&mut" && !e->m_Args[0]->m_MutablePlace && !MutableIndex(*e->m_Args[0]))
        {
            const bool k_SharedSelf = [&]()
            {
                if (m_Module.m_LanguageMode != LanguageMode::Beta2026 || !m_CurrentFunction ||
                    m_CurrentFunction->m_WrittenReceiverMode != Function::WrittenReceiverMode::Shared)
                {
                    return false;
                }
                const Expr* cur = e->m_Args[0].Get();
                while (cur &&
                       (cur->m_Kind == Expr::Kind::Member || cur->m_Kind == Expr::Kind::Index ||
                        cur->m_Kind == Expr::Kind::Dereference) &&
                       !cur->m_Args.empty())
                {
                    cur = cur->m_Args[0].Get();
                }
                return cur && cur->m_Kind == Expr::Kind::Name &&
                       (cur->m_Text == "self" || cur->m_Text.starts_with("self."));
            }();
            FailNonthrowing(m_S, "E0104",
                            k_SharedSelf
                                ? "an exclusive borrow requires a mutable place; declare this method 'mut fn' to "
                                  "mutate 'self'"
                                : "an exclusive borrow requires a mutable place",
                            e->m_Span);
            return;
        }
        RefusePackedBorrow(*e->m_Args[0], "`" + e->m_Text + "`");
        if (Aborted())
        {
            return;
        }
        e->m_Type = Type::Compose(e->m_Text == "&mut" ? Type::Form::MutableReference : Type::Form::SharedReference,
                                  e->m_Args[0]->m_Type);
        // An explicit borrow of a fixed array forms a view of the same mutability where one
        // is expected: `&a` a Slice<T>, `&mut a` a SliceMut<T>.
        if (expected && expected->Slice() && e->m_Type.m_Form == expected->m_Form &&
            e->m_Args[0]->m_Type.m_Form == Type::Form::Array &&
            *e->m_Args[0]->m_Type.m_Element == *expected->m_Element->m_Element)
        {
            e->m_Type = *expected;
        }
        break;
    case Expr::Kind::RawAddress:
    {
        // Spec 15 Raw memory rule 2: safe, no reference made (the borrow engine checks
        // only the place's move state, D579). `&raw mut` needs a mutable place.
        {
            // `&raw *p` / `&raw (*p).f[i]`: the projected `*p` is no access (op 2 safe form);
            // an index operand (`&raw a[*p]`) still reads.
            Expr* projected = e->m_Args[0].Get();
            while (projected->m_Kind == Expr::Kind::Member || projected->m_Kind == Expr::Kind::Index)
            {
                projected = projected->m_Args[0].Get();
            }
            const bool k_Marked =
                projected->m_Kind == Expr::Kind::Dereference && m_RawOperands.insert(projected).second;
            const struct Unmark
            {
                std::unordered_set<const Expr*>& m_Set;
                const Expr* m_Expr;
                bool m_Active;
                ~Unmark()
                {
                    if (m_Active)
                    {
                        m_Set.erase(m_Expr);
                    }
                }
            } k_Unmark{m_RawOperands, projected, k_Marked};
            const PlaceMark k_Operand{m_PlaceOperands, e->m_Args[0].Get()};
            Expression(e->m_Args[0]);
        }
        if (Aborted())
        {
            return;
        }
        const auto& place = *e->m_Args[0];
        if (!place.m_IsPlace)
        {
            FailNonthrowing(m_S, "E0836", "`&raw` operand is not a place", e->m_Span);
            return;
        }
        RefuseBitfieldBorrow(place, "`" + e->m_Text + "`");
        if (Aborted())
        {
            return;
        }
        const bool k_Writable = e->m_Text == "&raw mut";
        if (k_Writable && !place.m_MutablePlace && !MutableIndex(*e->m_Args[0]))
        {
            if (ForeignRoot(place) >= 0)
            {
                FailNonthrowing(m_S, "E0602", "`&raw mut` of read-only C storage (`extern C let`)", e->m_Span);
                return;
            }
            FailNonthrowing(m_S, "E0104", "`&raw mut` requires a mutable place", e->m_Span);
            return;
        }
        e->m_Type = Type::Compose(k_Writable ? Type::Form::Pointer : Type::Form::ConstPointer, place.m_Type);
        // Catalogue A23: the address of an Indirect parameter's slot may escape the call.
        const Expr* root = &place;
        while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
               !root->m_Args[0]->m_Type.Reference())
        {
            root = root->m_Args[0].Get();
        }
        if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.Empty() && m_CurrentFunction)
        {
            for (auto& p : m_CurrentFunction->m_Parameters)
            {
                p.m_RawAddress = p.m_RawAddress || p.m_Symbol == root->m_Symbol;
            }
        }
        break;
    }
    case Expr::Kind::Dereference:
    {
        // `**p` reads through the reference stored at `*p`; no loan is copied out.
        const PlaceMark k_Operand{m_PlaceOperands, e->m_Args[0].Get()};
        Expression(e->m_Args[0]);
    }
        if (Aborted())
        {
            return;
        }
        if (e->m_Args[0]->m_Type.Pointer())
        {
            // Spec 15 Raw memory rule 3 / history.md#raw-memory op 2: `*p` as a place (read,
            // write, projection) is unsafe; `&raw *p` (and `&raw (*p).f`) only computes an
            // address.
            if (m_UnsafeDepth == 0 && !m_RawOperands.contains(e.Get()))
            {
                RecordStop(m_S, DiagnosticRules::Error(
                                    m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                                    "dereferencing a raw pointer requires an `unsafe { }` block (the "
                                    "pointer must be valid, aligned and point to a live value)",
                                    "unsafe-operation",
                                    "Verify the operation's safety requirements before introducing an unsafe "
                                    "block."));
                return;
            }
            e->m_Type = *e->m_Args[0]->m_Type.m_Element;
            if (const auto k_Opaque = m_Program.m_Structures->find(e->m_Type.m_Name);
                e->m_Type.m_Form == Type::Form::Named && k_Opaque != m_Program.m_Structures->end() &&
                k_Opaque->second->m_COpaque && !m_RawOperands.contains(e.Get()))
            {
                // HX1.5 (L622): a c opaque pointee (`Op*`, `H*` with `type H = Op;`) has no
                // size or value, so `*p` forms no place, as read / write refuse it.
                FailNonthrowing(m_S, "E0607",
                                "dereferencing needs a sized pointee; c opaque type '" + k_Opaque->second->m_Name +
                                    "' has no size or value",
                                e->m_Span);
                return;
            }
            e->m_IsPlace = true;
            e->m_MutablePlace = e->m_Args[0]->m_Type.m_Form == Type::Form::Pointer;
            RawValueCheck(*e);
            break;
        }
        if (e->m_Args[0]->m_Type.InterfaceReference())
        {
            FailNonthrowing(m_S, "E0102",
                            "an interface reference " + Display(e->m_Args[0]->m_Type) +
                                " has no readable referent; call its methods",
                            e->m_Span);
            return;
        }
        if (!e->m_Args[0]->m_Type.Reference() && e->m_Args[0]->m_Type.m_Form != Type::Form::Owner)
        {
            FailNonthrowing(m_S, "E0102", "dereferencing requires a safe reference", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Type.m_Form == Type::Form::Owner)
        {
            auto value = std::move(e->m_Args[0]);
            DereferenceOne(value);
            if (Aborted())
            {
                return;
            }
            e = std::move(value);
            break;
        }
        e->m_Type = *e->m_Args[0]->m_Type.m_Element;
        e->m_IsPlace = true;
        e->m_MutablePlace =
            e->m_Args[0]->m_Type.m_Form == Type::Form::MutableReference && !ThroughShared(*e->m_Args[0]);
        break;
    case Expr::Kind::Move:
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        CheckMove(*e);
        break;
    case Expr::Kind::Null:
        if (!expected || expected->m_Form != Type::Form::Optional)
        {
            FailNonthrowing(m_S, "E0102", "null requires an expected optional type", e->m_Span);
            return;
        }
        e->m_Type = *expected;
        break;
    case Expr::Kind::Present:
    case Expr::Kind::OptionalTest:
    case Expr::Kind::PointerMethod: // made from a checked Call / MethodCall, never re-checked
        if (e->m_Text == "caller_location")
        {
            break;
        }
        std::fputs("internal error: expression checked twice\n", stderr);
        std::fflush(stderr);
        std::abort();
    case Expr::Kind::Integer:
        if (e->m_EmbedPending)
        {
            // Only load_program reads embed files; a bare parse + check never does.
            FailNonthrowing(m_S, "E0891",
                            e->m_Literal == Expr::Literal::DirEntries
                                ? "@build::embed_dir directory not read here (no package load)"
                                : "@build::embed file not read here (no package load)",
                            e->m_Span);
            return;
        }
        if (e->m_Literal == Expr::Literal::Bytes)
        {
            // L4: `@build::embed` bytes are a static read-only `Slice<u8>` view.
            e->m_Type = EmbedBytesType();
        }
        else if (e->m_Literal == Expr::Literal::DirEntries)
        {
            // L4: `@build::embed_dir` entries are a static read-only
            // `Slice<(StringView, Slice<u8>)>` view.
            e->m_Type = EmbedDirType(m_Program, m_Unit, e->m_Span);
        }
        else if (e->m_Literal == Expr::Literal::Text)
        {
            // A string literal is a static view: typed without importing StringView.
            e->m_Type = StringViewType(m_Program, m_S, e->m_Span);
        }
        else if (e->m_Literal == Expr::Literal::CText || e->m_Literal == Expr::Literal::WText)
        {
            // R6a.9f: a C string literal is a static CStr / WStr, no import needed
            // (SA.5: the lang item struct, its leaf auto-loaded by the parser).
            e->m_Type = LangItemType(m_Program, e->m_Literal == Expr::Literal::CText ? LangItem::CStr : LangItem::WStr,
                                     m_S, e->m_Span);
        }
        else if (e->m_Literal != Expr::Literal::Number)
        {
            // The lexer already checked the scalar (E0008 / E0009); `text` is its value.
            e->m_Type = Type{e->m_Literal == Expr::Literal::Char ? "char" : "u8"};
            e->m_Constant = Integer(*e, Type{"u32"});
        }
        else if (expected && expected->Floating())
        {
            e->m_Type = *expected;
            e->m_FloatingConstant = Floating(*e, e->m_Type);
        }
        else
        {
            e->m_Type = expected && expected->Integer() ? *expected : Type{"i32"};
            e->m_Constant = Integer(*e, e->m_Type);
        }
        if (Aborted())
        {
            return;
        }
        break;
    case Expr::Kind::Float:
        e->m_Type = expected && expected->Floating() ? *expected : Type{"f64"};
        e->m_FloatingConstant = Floating(*e, e->m_Type);
        if (Aborted())
        {
            return;
        }
        break;
    case Expr::Kind::Boolean:
        e->m_Type = Type{"bool"};
        e->m_Constant = e->m_Text == "true";
        break;
    case Expr::Kind::Name:
    {
        if ((e->m_Text == "self" || e->m_Text.starts_with("self.")) && !m_Scopes.HasLocalRoot("self"))
        {
            if (const Function* assoc = AssociatedFnForSelf(m_Module, m_CurrentFunction))
            {
                const std::string k_AssocName = FormatAssociatedName(assoc->m_Name);
                FailNonthrowing(m_S, "E0100",
                                assoc == m_CurrentFunction
                                    ? "associated function '" + k_AssocName +
                                          "' has no 'self' receiver; add a receiver parameter or pass an instance "
                                          "explicitly"
                                    : "closure inside associated function '" + k_AssocName +
                                          "' cannot use 'self' because '" + k_AssocName + "' has no 'self' receiver",
                                e->m_Span);
                return;
            }
        }
        RefuseCapture(e->m_Text, e->m_Span);
        if (Aborted())
        {
            return;
        }
        if (auto* closure = CapturingClosure(e->m_Text, e->m_Span))
        {
            InheritTargetFeatures(*closure);
            ClosureValue(e, *closure, expected, callbackResult);
            if (Aborted())
            {
                return;
            }
            if (expected)
            {
                Coerce(e, *expected);
            }
            return;
        }
        if (Aborted())
        {
            return;
        }
        if (VariantNamed(e->m_Text, e->m_Span, expected, e.Get()))
        {
            e->m_Kind = Expr::Kind::Variant;
            Expression(e, expected);
            return;
        }
        if (Aborted())
        {
            return;
        }
        if (AssociatedConstant(*e))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (auto* named = NamedFunctionValue(e->m_Text, e->m_Span))
        {
            RefuseBuiltinReference(*named, e->m_Span);
            if (Aborted())
            {
                return;
            }
            InheritTargetFeatures(*named);
            if (named->m_Closure)
            {
                RecordBodyEffect(m_Program, SummaryEffect::Closure);
                const ClosureContext k_Ctx = ClosureContextOf(expected.m_Ptr, callbackResult.m_Ptr);
                const bool k_FilledParams = FillClosureContext(m_S, m_CurrentFunction, *named, k_Ctx, e->m_Span);
                if (Aborted())
                {
                    return;
                }
                InferClosure(*named, k_Ctx.m_Result ? ExpectedType(&*k_Ctx.m_Result) : ExpectedType{}, k_FilledParams);
                if (Aborted())
                {
                    return;
                }
                if (named->m_AsyncFunction && !(expected && expected->FnPointer()))
                {
                    const Type k_OpType = EnsureAsyncOperation(m_Program, m_Unit, m_S, *named);
                    if (Aborted())
                    {
                        return;
                    }
                    if (k_OpType.ContainsBorrow())
                    {
                        ClosureValue(e, *named, expected, callbackResult);
                        if (Aborted())
                        {
                            return;
                        }
                        if (expected)
                        {
                            Coerce(e, *expected);
                        }
                        return;
                    }
                }
                if (named->m_Result.ContainsBorrow() && !named->m_BorrowSource)
                {
                    ValidateClosureBorrowResult(m_S, *named, named->m_Result);
                    if (Aborted())
                    {
                        return;
                    }
                }
            }
            else
            {
                InferClosure(*named, expected && expected->FnPointer() ? ExpectedType(expected->m_Element.get())
                                                                       : callbackResult);
                if (Aborted())
                {
                    return;
                }
            }
            // R4d d2: a named function as a value is its `fn(..)` pointer.
            if (e->m_TypeArgs && !e->m_TypeArgsOnType && !e->m_OwnerTypeArgs && named->m_Generics.empty())
            {
                FailNonthrowing(m_S, "E0102", "'" + e->m_Text + "' is not generic; drop the type arguments",
                                GenericNameSpan(m_S, *e));
                return;
            }
            // RF2.d.7 (Veyl): a non-capturing literal naming the enclosing fn's type params
            // (`fn(p: &mut Pass<B>) {..}`) is that fn's own instance, `$closure<N><B..>`,
            // as a capturing one is (D755); each instance of the fn substitutes it.
            if (!e->m_TypeArgs && !e->m_OwnerTypeArgs && ParametricClosure(*named))
            {
                TypeArguments args;
                for (const auto& g : named->m_Generics)
                {
                    args.push_back({Type{g.m_Name}, nullptr, e->m_Span});
                }
                e->m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
            }
            if (!e->m_TypeArgs && !e->m_OwnerTypeArgs && !e->m_TypeArgsOnType && !named->m_Generics.empty() &&
                !named->m_Closure && !ParametricClosure(*named) && expected)
            {
                const Type* sig = nullptr;
                if (expected->FnPointer())
                {
                    sig = &*expected;
                }
                else if ((expected->Reference() || expected->m_Form == Type::Form::Owner) && expected->m_Element &&
                         expected->m_Element->FnInterface())
                {
                    sig = expected->m_Element.get();
                }
                if (sig && sig->m_Params && sig->m_Element && sig->m_Params->size() == named->m_Parameters.size())
                {
                    Bindings bound(named->m_Generics.size());
                    bool matched = true;
                    for (size_t i = 0; i < named->m_Parameters.size() && matched; ++i)
                    {
                        matched = Unify(*named, named->m_Parameters[i].m_Type, (*sig->m_Params)[i], bound);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                    if (matched)
                    {
                        matched = Unify(*named, named->m_Result, *sig->m_Element, bound);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                    if (matched && std::ranges::all_of(bound,
                                                       [](const auto& b)
                                                       {
                                                           return b.has_value();
                                                       }))
                    {
                        TypeArguments args;
                        args.reserve(bound.size());
                        for (const auto& b : bound)
                        {
                            if (b)
                            {
                                Type arg = *b;
                                args.push_back({std::move(arg), nullptr, e->m_Span, true});
                            }
                        }
                        e->m_TypeArgs = std::make_shared<const TypeArguments>(std::move(args));
                    }
                }
            }
            const bool k_Instance = (e->m_TypeArgs || e->m_OwnerTypeArgs) && !named->m_Generics.empty();
            e->m_Type = k_Instance ? GenericFunctionValue(e, *named) : FunctionPointerOf(*named, e->m_Span);
            if (Aborted())
            {
                return;
            }
            m_Links.IndexCall(*e, *named, false);
            if (const auto k_Info = FindDeprecation(named->m_Annotations))
            {
                EmitDeprecationWarning(m_Program, m_Unit, m_S, e->m_Span, named->m_Name, *k_Info, named);
            }
            // A generic instance keeps the link name generic_call recorded; inside a
            // generic body none is recorded and the clone substitutes it.
            if (!k_Instance || e->m_LinkName.Empty())
            {
                e->m_LinkName = named->m_LinkName;
            }
            e->m_Symbol = -1;
            e->m_DynSlot = Expr::k_FnPointerSlot;
            e->m_IsPlace = false;
            e->m_MutablePlace = false;
            break;
        }
        if (Aborted())
        {
            return;
        }
        {
            // `m::C.x.y` (PF1.c debt): the parser folds the dots into the name; a qualified
            // constant / static has no dotted member, so check it as `(m::C).x.y`.
            if (const auto k_Dot = QualifiedValueEnd(e->m_Text); k_Dot != std::string::npos)
            {
                std::vector<std::string> fields;
                for (auto begin = k_Dot + 1;;)
                {
                    const auto k_Next = e->m_Text.find('.', begin);
                    fields.push_back(e->m_Text.substr(begin, k_Next - begin));
                    if (k_Next == std::string::npos)
                    {
                        break;
                    }
                    begin = k_Next + 1;
                }
                e->m_Text.resize(k_Dot);
                for (auto& name : fields)
                {
                    auto member = MakeExpr();
                    member->m_Kind = Expr::Kind::Member;
                    member->m_Text = std::move(name);
                    member->m_Span = e->m_Span;
                    member->m_Args.push_back(std::move(e));
                    e = std::move(member);
                }
                Expression(e, expected);
                return;
            }
        }
        if (!m_Scopes.HasLocalRoot(e->m_Text) && !e->m_TypeArgs)
        {
            if (const GenericParam* p = ConstParameter(m_Program, e->m_Text))
            {
                e->m_Type = *p->m_ConstType;
                e->m_Symbol = -1;
                e->m_Constant.Reset();
                e->m_FloatingConstant.reset();
                e->m_LinkName.Clear();
                e->m_IsPlace = false;
                e->m_MutablePlace = false;
                if (IsConstArgument(p->m_Type))
                {
                    e->m_Constant = ConstArgumentValue(p->m_Type);
                }
                break;
            }
        }
        const auto& b = Lookup(e->m_Text, e->m_Span);
        if (Aborted())
        {
            return;
        }
        if (b.m_Foreign && m_UnsafeDepth == 0)
        {
            // Spec 14: C may alias or synchronize on it; reads and writes are unsafe.
            const auto k_Message = "access to C storage '" + e->m_Text + "' requires an `unsafe { }` block";
            if (m_BorrowedRoot == e.Get())
            {
                auto diagnostic = DiagnosticRules::Error(
                    m_S, DiagnosticRules::k_ForeignBorrow, e->m_Span, k_Message, "borrow-c-storage",
                    "Even in an unsafe block, C storage cannot supply a safe reference or view.");
                if (diagnostic.m_Facts)
                {
                    diagnostic.m_Facts->m_Place = e->m_Text;
                }
                RecordStop(m_S, std::move(diagnostic));
                return;
            }
            auto diagnostic = DiagnosticRules::Error(
                m_S, DiagnosticRules::k_MissingStorageUnsafe, e->m_Span, k_Message, "access-c-storage",
                "Verify the lifetime, aliasing and synchronization requirements of the C storage.");
            if (diagnostic.m_Facts)
            {
                diagnostic.m_Facts->m_Place = e->m_Text;
            }
            RecordStop(m_S, std::move(diagnostic));
            return;
        }
        m_Links.IndexName(*e);
        if (b.m_View)
        {
            ViewConstantUse(*e, *b.m_View);
            break;
        }
        if (b.m_Composite)
        {
            e = CompositeUse(*b.m_Composite->m_Expr, e->m_Span);
            break;
        }
        if (m_ConstForSymbols.contains(b.m_Id) && !m_AllowMetaReceiver)
        {
            const ConstForHandle k_H = m_ConstForSymbols.at(b.m_Id);
            const char* kindName = k_H == ConstForHandle::Variant  ? "Variant"
                                   : k_H == ConstForHandle::Method ? "Method"
                                                                   : "Field";
            FailNonthrowing(m_S, "E0805",
                            std::string("compile-time descriptor '") + e->m_Text +
                                "' cannot leave `const for` (call `meta::" + kindName + "` methods directly on it)",
                            e->m_Span);
            return;
        }
        if (m_AsyncLetPolls.contains(b.m_Id) && !m_AllowAsyncLetAwait)
        {
            FailNonthrowing(m_S, "E0102",
                            "`async let` binding '" + e->m_Text + "' can only be consumed with `await " + e->m_Text +
                                "`",
                            e->m_Span);
            return;
        }
        e->m_Type = b.m_Type;
        e->m_Symbol = b.m_Id;
        e->m_Constant = b.m_Constant;
        e->m_FloatingConstant = b.m_FloatingConstant;
        e->m_LinkName = b.m_LinkName;
        e->m_IsPlace = true;
        e->m_MutablePlace = b.m_Mut;
        break;
    }
    case Expr::Kind::Initializer:
    {
        if (e->m_Text == "$tuple")
        {
            const Structure* want = expected ? TupleStructure(m_Program, *expected) : nullptr;
            if (want && want->m_Fields.size() != e->m_Args.size())
            {
                FailNonthrowing(m_S, "E0102",
                                "tuple literal has " + std::to_string(e->m_Args.size()) + " elements; expected " +
                                    std::to_string(want->m_Fields.size()),
                                e->m_Span);
                return;
            }
            std::vector<Type> elements;
            elements.reserve(e->m_Args.size());
            e->m_FieldIndices.reserve(e->m_Args.size());
            for (size_t i = 0; i < e->m_Args.size(); ++i)
            {
                const std::optional<Type> k_ElemExpected =
                    want ? std::optional<Type>{want->m_Fields[i].m_Type} : std::nullopt;
                Expression(e->m_Args[i], k_ElemExpected);
                if (Aborted())
                {
                    return;
                }
                if (e->m_Args[i]->m_Type.m_Name == "void")
                {
                    FailNonthrowing(m_S, "E0102", "tuple elements must be value types", e->m_Args[i]->m_Span);
                    return;
                }
                elements.push_back(e->m_Args[i]->m_Type);
                e->m_FieldIndices.push_back(i);
            }
            e->m_Type = MakeTuple(m_Program, &m_Unit, std::move(elements), e->m_Span);
            break;
        }
        if (e->m_UpdateBase && e->m_Text.empty())
        {
            FailNonthrowing(m_S, "E0102", "copy update '..base' requires a named struct literal", e->m_Span);
            return;
        }
        std::vector<bool> checked;
        auto inferred = InferLiteral(e, expected, checked);
        if (Aborted())
        {
            return;
        }
        if (!inferred)
        {
            const auto k_Resolved = VariantNamed(e->m_Text, e->m_Span, expected, e.Get());
            if (Aborted())
            {
                return;
            }
            if (k_Resolved)
            {
                if (e->m_UpdateBase)
                {
                    FailNonthrowing(m_S, "E0102", "copy update '..base' requires a named struct literal", e->m_Span);
                    return;
                }
                e->m_Kind = Expr::Kind::Variant;
                Expression(e, expected);
                return;
            }
        }
        if (inferred)
        {
            e->m_Type = std::move(*inferred);
        }
        else if (!e->m_Text.empty())
        {
            e->m_Type = LiteralType(*e, expected);
            if (Aborted())
            {
                return;
            }
        }
        else if (expected)
        {
            e->m_Type = *expected;
        }
        else
        {
            FailNonthrowing(m_S, "E0102", "unnamed initializer requires an expected nominal struct type", e->m_Span);
            return;
        }
        const auto k_Found = m_Program.m_Structures->find(e->m_Type.m_Name);
        if (k_Found == m_Program.m_Structures->end())
        {
            FailNonthrowing(m_S, "E0102", "initializer requires a nominal struct type", e->m_Span);
            return;
        }
        const auto& structure = *k_Found->second;
        if (structure.m_Tuple)
        {
            FailNonthrowing(m_S, "E0102",
                            "tuple type '" + DisplayType(e->m_Type) +
                                "' cannot be initialized with '{ ... }'; use '(a, b)'",
                            e->m_Span);
            return;
        }
        if (e->m_UpdateBase)
        {
            if (structure.m_Poisoned)
            {
                RecordPoisoned();
                return;
            }
            const char* reason = nullptr;
            std::optional<std::unordered_set<std::string_view>> linearSeen;
            if (structure.m_CUnion)
            {
                reason = "foreign-layout union";
            }
            else if (structure.m_CLayout)
            {
                reason = "foreign-layout struct";
            }
            else if (Layout::PackedCap(structure.m_Annotations) != 0)
            {
                reason = "packed struct";
            }
            else if (std::ranges::any_of(structure.m_Fields,
                                         [](const Field& field)
                                         {
                                             return Layout::BitWidth(field) != 0;
                                         }))
            {
                reason = "bitfield struct";
            }
            else if (structure.m_RefStruct || e->m_Type.ContainsBorrow())
            {
                reason = "borrowed type";
            }
            else if (structure.m_Linear || HoldsLinear(e->m_Type, linearSeen))
            {
                reason = "linear type";
            }
            else if (structure.HasDestructor())
            {
                reason = "type with a destructor";
            }
            else if (structure.m_Distinct || structure.m_CEnum || structure.m_COpaque || structure.m_Closure ||
                     structure.m_AsyncFn)
            {
                reason = "not a plain struct";
            }
            else if (!e->m_Type.Copyable())
            {
                reason = "non-Copy type";
            }
            if (reason)
            {
                FailNonthrowing(m_S, "E0102", std::string("this update requires a copyable record (") + reason + ")",
                                e->m_Span);
                return;
            }
            if (structure.m_ModuleName != m_Module.m_Name && !structure.m_PublicSymbol)
            {
                FailNonthrowing(m_S, "E0111", "containing type is private to module " + structure.m_ModuleName,
                                e->m_Span);
                return;
            }
        }
        if (e->m_Text.empty() || (!e->m_TypeArgs && structure.m_InstanceOf))
        {
            const Structure& base = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
            if (const auto k_Info = FindDeprecation(base.m_Annotations))
            {
                EmitDeprecationWarning(m_Program, m_Unit, m_S, e->m_Span, base.m_Name, *k_Info, &base);
            }
        }
        m_Links.IndexInitializer(*e);
        std::set<size_t> seen;
        for (size_t i = 0; i < e->m_Args.size(); ++i)
        {
            ProbeInitializer(m_Program, m_Unit, *e, i);
            auto [f, index] = ResolveField(e->m_Type, e->m_FieldNames[i], e->m_Args[i]->m_Span);
            if (Aborted() || !f)
            {
                return;
            }
            if (!seen.insert(index).second)
            {
                FailNonthrowing(m_S, "E0101", "duplicate initializer field '" + f->m_Name + "'", e->m_Args[i]->m_Span);
                return;
            }
            {
                Span fspan = e->m_Args[i]->m_FieldShorthand
                                 ? e->m_Args[i]->m_Span
                                 : IdentifierBefore(m_S.m_Text, e->m_Args[i]->m_Span.m_Start, ':');
                if (fspan.m_End <= fspan.m_Start)
                {
                    fspan = e->m_Args[i]->m_Span;
                }
                WarnFieldDeprecated(m_Program, m_Unit, m_S, structure, index, fspan);
            }
            e->m_FieldIndices.push_back(index);
            if (i < checked.size() && checked[i])
            {
                Coerce(e->m_Args[i], f->m_Type);
            }
            else
            {
                Expression(e->m_Args[i], f->m_Type);
            }
            if (Aborted())
            {
                return;
            }
            if (!structure.m_CUnion)
            {
                BitConstant(Layout::BitWidth(*f), f->m_Type, *e->m_Args[i]); // L18
                if (Aborted())
                {
                    return;
                }
            }
        }
        if (structure.m_CUnion)
        {
            // Spec section 15: a `c union` initializer names exactly one member (safe).
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0103",
                                "c union initializer must name exactly one member, got " +
                                    std::to_string(e->m_Args.size()),
                                e->m_Span);
                return;
            }
            break;
        }
        if (e->m_UpdateBase)
        {
            if (e->m_UpdateBase->m_Kind == Expr::Kind::Move)
            {
                FailNonthrowing(m_S, "E0102", "copy update base is copied and cannot be moved",
                                e->m_UpdateBase->m_Span);
                return;
            }
            Expression(e->m_UpdateBase, e->m_Type);
            if (Aborted())
            {
                return;
            }
            if (e->m_UpdateBase->m_Type != e->m_Type)
            {
                FailNonthrowing(m_S, "E0102",
                                "copy update base must have exact type '" + DisplayType(e->m_Type) + "', found '" +
                                    DisplayType(e->m_UpdateBase->m_Type) + "'",
                                e->m_UpdateBase->m_Span);
                return;
            }
        }
        for (size_t i = 0; i < structure.m_Fields.size(); ++i)
        {
            if (seen.contains(i))
            {
                continue;
            }
            if (e->m_UpdateBase)
            {
                const auto& field = structure.m_Fields[i];
                if (structure.m_ModuleName != m_Module.m_Name &&
                    (!field.m_PublicSymbol || PackageHidden(m_Program, m_Unit, field, structure.m_ModuleName)))
                {
                    const Span k_Span =
                        e->m_UpdateBaseSpan.m_End > e->m_UpdateBaseSpan.m_Start ? e->m_UpdateBaseSpan : e->m_Span;
                    FailNonthrowing(m_S, "E0111",
                                    "field '" + field.m_Name + "' is private to module " + structure.m_ModuleName,
                                    k_Span);
                    return;
                }
                continue;
            }
            auto value = FieldDefault(structure, i, e->m_Span);
            if (Aborted())
            {
                return;
            }
            if (value)
            {
                e->m_FieldNames.push_back(structure.m_Fields[i].m_Name);
                e->m_FieldIndices.push_back(i);
                e->m_Args.push_back(std::move(value));
                continue;
            }
            FailNonthrowing(m_S, "E0103",
                            "missing required initializer field '" + structure.m_Fields[i].m_Name + "'" +
                                (e->m_RestDefaults ? " (`..` fills only fields with a default)" : ""),
                            e->m_Span);
            return;
        }
        break;
    }
    case Expr::Kind::Member:
    {
        {
            const PlaceMark k_Base{m_PlaceOperands, e->m_Args[0].Get()};
            Expression(e->m_Args[0]);
        }
        if (Aborted())
        {
            return;
        }
        MemberOfCheckedBase(e);
        break;
    }
    case Expr::Kind::Call:
    case Expr::Kind::MethodCall:
    {
        // D671: a deferred const item's layout query folds like in a body.
        if (m_ConstantInitializer && e->m_Kind == Expr::Kind::Call &&
            ((LayoutQueryName(m_Program, m_Unit, *e) && MemoryIntrinsic(e)) ||
             (MetaBuiltinName(e->m_Text) == "has_hidden" && MetaBuiltin(e))))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (e->m_Kind == Expr::Kind::Call && IntMethod(e))
        {
            break; // H7.1 `T.from_be(v)` / `T.from_le_bytes(b)` ..
        }
        if (Aborted())
        {
            return;
        }
        if (e->m_Kind == Expr::Kind::Call && SimdMethod(e))
        {
            break; // H7.3 `f32x4.splat(x)` / `f32x4.from_array(a)`
        }
        if (Aborted())
        {
            return;
        }
        if (m_ConstantInitializer && IntConstantCall(e))
        {
            break; // H7.1 `K.count_ones()` in a const initializer folds
        }
        if (Aborted())
        {
            return;
        }
        if (m_ConstantInitializer)
        {
            // Signatures are not resolved yet while constants are checked: resolve the
            // callee name only, so unknown functions keep E0100.
            if (e->m_Kind == Expr::Kind::Call && !m_Scopes.HasLocalRoot(e->m_Text))
            {
                const auto* found = FindFunction(e->m_Text, e->m_Span);
                if (Aborted())
                {
                    return;
                }
                if (!found)
                {
                    FailLookup(m_Program, m_Unit, e->m_Text, e->m_Span, MissingLookup::Function);
                    return;
                }
            }
            FailNonthrowing(m_S, "E0901",
                            "constant requires a scalar constant expression; function evaluation is "
                            "not implemented",
                            e->m_Span);
            return;
        }
        if (CharFromU32(*e))
        {
            // The one checked u32 -> char entry (D535): a Cast to char?, null when the value
            // is a surrogate or above 0x10FFFF.
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0127", "char.from_u32 takes one u32", e->m_Span);
                return;
            }
            Expression(e->m_Args[0], Type{"u32"});
            if (Aborted())
            {
                return;
            }
            if (const auto& value = e->m_Args[0]->m_Constant;
                value && (*value > 0x10ffff || (*value >= 0xd800 && *value <= 0xdfff)))
            {
                FailNonthrowing(m_S, "E0501", "constant is not a Unicode scalar value", e->m_Span);
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Text.clear();
            e->m_Type = Type::Compose(Type::Form::Optional, Type{"char"});
            e->m_CastType = e->m_Type;
            break;
        }
        if (RetypePrimitive(*e))
        {
            // D556 / D687: unsafe retype. The caller promises `bytes` is UTF-8 (std's
            // `utf8::view` validates first); the StringView
            // shares the slice's {ptr, len}, so lowering is the identity Cast `bytes()` uses.
            if (m_UnsafeDepth == 0)
            {
                RecordStop(m_S, DiagnosticRules::Error(
                                    m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                                    "StringView.from_utf8_unchecked requires an `unsafe { }` block", "unsafe-operation",
                                    "Verify the operation's safety requirements before introducing an unsafe "
                                    "block."));
                return;
            }
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0127", "StringView.from_utf8_unchecked takes one Slice<u8>", e->m_Span);
                return;
            }
            Expression(e->m_Args[0],
                       Type::Compose(Type::Form::SharedReference, Type::Array(Type{"u8"}, Type::k_Unsized)));
            if (Aborted())
            {
                return;
            }
            const Type k_SvType = StringViewType(m_Program, m_S, e->m_Span);
            if (Aborted())
            {
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Text.clear();
            e->m_Type = k_SvType;
            e->m_CastType = e->m_Type;
            // D776: the view keeps the slice's bytes and its loans (src/borrow/evaluate.cc).
            break;
        }
        if (e->m_Kind == Expr::Kind::Call)
        {
            bool handled = MemoryIntrinsic(e, expected);
            if (Aborted())
            {
                return;
            }
            if (!handled)
            {
                handled = AtomicFence(e);
                if (Aborted())
                {
                    return;
                }
            }
            if (!handled)
            {
                handled = VendorIntrinsic(e);
                if (Aborted())
                {
                    return;
                }
            }
            if (!handled)
            {
                handled = FastMathCall(e);
                if (Aborted())
                {
                    return;
                }
            }
            if (!handled)
            {
                handled = MetaBuiltin(e);
                if (Aborted())
                {
                    return;
                }
            }
            if (handled)
            {
                break;
            }
        }
        if (e->m_Kind == Expr::Kind::Call && e->m_Text == "static_assert" && !m_Scopes.HasLocalRoot(e->m_Text))
        {
            // D670: a module item or block statement only, never a value.
            if (e.Get() != m_AssertStatement)
            {
                FailNonthrowing(m_S, "E0102", "static_assert is a module item or block statement, not an expression",
                                e->m_Span);
                return;
            }
            // c-raw-mem-ed4: keep the folded condition for LSP hover; lowering reads only
            // the `true` constant.
            StaticAssertion(e, true);
            break;
        }
        if (e->m_Kind == Expr::Kind::Call && e->m_Text == "assert" && !m_Scopes.HasLocalRoot(e->m_Text) &&
            !m_Functions.contains("assert"))
        {
            Assertion(e);
            break;
        }
        if (RawViewCall(*e))
        {
            RawView(e);
            break;
        }
        if (e->m_Kind == Expr::Kind::Call)
        {
            RefuseCapture(e->m_Text, e->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        if (e->m_Kind == Expr::Kind::Call && (e->m_Text == "self" || e->m_Text.starts_with("self.")) &&
            !m_Scopes.HasLocalRoot("self"))
        {
            if (const Function* assoc = AssociatedFnForSelf(m_Module, m_CurrentFunction))
            {
                const std::string k_AssocName = FormatAssociatedName(assoc->m_Name);
                FailNonthrowing(m_S, "E0100",
                                assoc == m_CurrentFunction
                                    ? "associated function '" + k_AssocName +
                                          "' has no 'self' receiver; add a receiver parameter or pass an instance "
                                          "explicitly"
                                    : "closure inside associated function '" + k_AssocName +
                                          "' cannot use 'self' because '" + k_AssocName + "' has no 'self' receiver",
                                e->m_Span);
                return;
            }
        }
        if (e->m_Kind == Expr::Kind::Call && e->m_Args.empty() && ConstantReceiver(e->m_Text))
        {
            const auto k_Dot = e->m_Text.find_last_of('.');
            auto object = MakeExpr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, k_Dot);
            object->m_ModuleSegments = e->m_ModuleSegments; // RF1.j `vk::E.V.raw()`
            object->m_TypeLevelPath = e->m_TypeLevelPath;
            e->m_ModuleSegments = 0;
            e->m_TypeLevelPath = false;
            object->m_Span = e->m_Span;
            e->m_Text = e->m_Text.substr(k_Dot + 1);
            e->m_Kind = Expr::Kind::MethodCall;
            e->m_Args.insert(e->m_Args.begin(), std::move(object));
        }
        if (e->m_Kind == Expr::Kind::Call && m_Scopes.HasLocalRoot(e->m_Text) &&
            e->m_Text.find('.') != std::string::npos)
        {
            const auto k_Dot = e->m_Text.find_last_of('.');
            auto object = MakeExpr();
            object->m_Kind = Expr::Kind::Name;
            object->m_Text = e->m_Text.substr(0, k_Dot);
            object->m_Span = e->m_Span;
            InvalidateHint(e.Get());
            e->m_Text = e->m_Text.substr(k_Dot + 1);
            e->m_Kind = Expr::Kind::MethodCall;
            e->m_Args.insert(e->m_Args.begin(), std::move(object));
        }
        if (DistinctConversion(e))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (BackedEnumEqMethod(e))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (IntMethod(e))
        {
            break; // H7.1 integer bit / byte methods
        }
        if (Aborted())
        {
            return;
        }
        if (CheckFloatMethod(e))
        {
            break; // H7.7 f32 / f64 math methods
        }
        if (Aborted())
        {
            return;
        }
        if (SimdMethod(e))
        {
            break; // H7.3 Simd lane methods
        }
        if (Aborted())
        {
            return;
        }
        Function* contextualFunction = nullptr;
        if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && e->m_Kind == Expr::Kind::Call && e->m_ContextualCall)
        {
            const std::string k_Member = e->m_Text.starts_with('.') ? e->m_Text.substr(1) : e->m_Text;
            if (!expected)
            {
                FailNonthrowing(m_S, "E0102",
                                "cannot resolve contextual call '." + k_Member +
                                    "(...)' without an expected type; add a type annotation or qualify as 'Type::" +
                                    k_Member + "(...)'",
                                e->m_Span);
                return;
            }
            Type owner = PeelProjectedExpected(*expected);
            if (owner.m_Form == Type::Form::Named && !m_Program.m_Structures->contains(owner.m_Name) &&
                !m_Program.m_Enumerations->contains(owner.m_Name) &&
                FindVisibleAlias(m_Program, m_Unit, owner.m_Name.Str()))
            {
                owner = ResolveType(m_Program, m_Unit, owner, e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            Function* resolved = nullptr;
            if (owner.m_Form == Type::Form::Parameter)
            {
                resolved = BoundMethod(owner, k_Member, e->m_Span, nullptr, false);
                if (Aborted())
                {
                    return;
                }
                if (!resolved)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "type parameter '" + owner.m_Name.Str() + "' has no associated requirement '" +
                                        k_Member + "' in its bounds",
                                    e->m_Span);
                    return;
                }
                e->m_CastType = owner;
            }
            else if (owner.m_Form == Type::Form::Named && (m_Program.m_Structures->contains(owner.m_Name) ||
                                                           m_Program.m_Enumerations->contains(owner.m_Name)))
            {
                resolved = FindMethod(owner, k_Member, e->m_Span, false);
                if (Aborted())
                {
                    return;
                }
                if (!resolved)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "type '" + DisplayType(owner) + "' has no associated function '" + k_Member + "'",
                                    e->m_Span);
                    return;
                }
                if (resolved->m_OwnerGenerics > 0 && !e->m_OwnerTypeArgs && !e->m_TypeArgsOnType)
                {
                    const std::vector<Type>* instArgs = nullptr;
                    if (const auto k_St = m_Program.m_Structures->find(owner.m_Name);
                        k_St != m_Program.m_Structures->end() && k_St->second->m_InstanceOf)
                    {
                        instArgs = &k_St->second->m_InstanceArgs;
                    }
                    else if (const auto k_En = m_Program.m_Enumerations->find(owner.m_Name);
                             k_En != m_Program.m_Enumerations->end() && k_En->second->m_InstanceOf)
                    {
                        instArgs = &k_En->second->m_InstanceArgs;
                    }
                    if (instArgs && !instArgs->empty())
                    {
                        auto seeded = std::make_shared<TypeArguments>();
                        for (const auto& ia : *instArgs)
                        {
                            seeded->push_back(TypeArgument{ia, nullptr, e->m_Span, true});
                        }
                        e->m_OwnerTypeArgs = std::move(seeded);
                    }
                }
            }
            else
            {
                FailNonthrowing(m_S, "E0102",
                                "cannot resolve contextual call '." + k_Member + "(...)' for expected type '" +
                                    DisplayType(owner) + "'; qualify as 'Type::" + k_Member + "(...)'",
                                e->m_Span);
                return;
            }
            if (resolved->m_Receiver)
            {
                FailNonthrowing(m_S, "E0102",
                                "'." + k_Member +
                                    "' requires an instance receiver and cannot be used as a contextual call",
                                e->m_Span);
                return;
            }
            e->m_ContextualCall = false;
            e->m_Text = owner.m_Form == Type::Form::Parameter ? (owner.m_Name.Str() + "." + k_Member)
                                                              : (FormatBetaTypeName(owner) + "::" + k_Member);
            contextualFunction = resolved;
        }
        if (!contextualFunction && FnPointerCall(e))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        const bool k_Instance = e->m_Kind == Expr::Kind::MethodCall;
        // A local with this name shadows the module function, but is not callable.
        for (auto i = m_Scopes.ReverseBegin(); i != m_Scopes.ReverseEnd(); ++i)
        {
            if (!k_Instance && i->contains(e->m_Text))
            {
                FailNonthrowing(m_S, "E0102", "binding '" + e->m_Text + "' is not callable", e->m_Span);
                return;
            }
        }
        if (k_Instance && (e->m_Text == "as_ptr" || e->m_Text == "as_mut_ptr"))
        {
            // H2.2c (D573): a view's data pointer, safe (no access). Slices only; an
            // array's first element is `&raw a[0]`.
            if (auto receiverType = Hint(e->m_Args[0]); receiverType && receiverType->Slice())
            {
                const bool k_Mut = e->m_Text == "as_mut_ptr";
                if (k_Mut && receiverType->m_Form != Type::Form::MutableReference)
                {
                    FailNonthrowing(m_S, "E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()", e->m_Span);
                    return;
                }
                if (e->m_Args.size() != 1 || e->m_TypeArgs)
                {
                    FailNonthrowing(m_S, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                    return;
                }
                ArrayBase(e->m_Args[0]);
                if (Aborted())
                {
                    return;
                }
                e->m_Kind = Expr::Kind::PointerMethod;
                e->m_Type = Type::Compose(k_Mut ? Type::Form::Pointer : Type::Form::ConstPointer,
                                          *receiverType->m_Element->m_Element);
                e->m_IsPlace = false;
                break;
            }
            if (Aborted())
            {
                return;
            }
        }
        if (k_Instance && AtomicMethod(e))
        {
            break;
        }
        if (Aborted())
        {
            return;
        }
        if (k_Instance && LookupPointerMethodInfo(e->m_Text))
        {
            auto receiverType = Hint(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            if (receiverType && receiverType->Pointer())
            {
                PointerMethod(e);
                break;
            }
        }
        Function* function = nullptr;
        const auto k_Builtin = k_Instance ? ArrayMethod(Hint(e->m_Args[0]).value_or(Type{}), e->m_Text) : std::nullopt;
        if (Aborted())
        {
            return;
        }
        if (k_Builtin && e->m_TypeArgs)
        {
            FailNonthrowing(m_S, "E0127", "'" + e->m_Text + "' is not generic; drop the type arguments", e->m_Span);
            return;
        }
        if (k_Builtin && e->m_Text == "slice")
        {
            // L1 (D-C205): one way to slice; the method is gone, no compat.
            FailNonthrowing(m_S, "E0102", "arrays and views have no method 'slice'; slice with `xs[a..b]`", e->m_Span);
            return;
        }
        if (k_Builtin && (e->m_Text == "bytes" || e->m_Text == "byte_len"))
        {
            // A StringView accessor: a Cast node (no new node kind), lowered as the view
            // itself (`bytes`) or its length field (`byte_len`).
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                return;
            }
            Expression(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            Dereference(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            e->m_Kind = Expr::Kind::Cast;
            e->m_Type = *k_Builtin;
            break;
        }
        if (k_Builtin)
        {
            if (e->m_Args.size() != 1)
            {
                FailNonthrowing(m_S, "E0127", "len() takes no arguments", e->m_Span);
                return;
            }
            ArrayBase(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            e->m_Kind = Expr::Kind::Length;
            e->m_Type = Type{"usize"};
            break;
        }
        const auto k_OperatorMethod = m_OperatorMethods.find(e->NodeId());
        const bool k_FromOperator = k_OperatorMethod != m_OperatorMethods.end();
        if (contextualFunction)
        {
            function = contextualFunction;
        }
        else if (k_FromOperator)
        {
            function = k_OperatorMethod->second; // c7: the operand types chose it
            // A scalar receiver (`2.0 * v`, D735) types an untyped literal left operand;
            // so does a flag set (`.a | .b`, L-6 D1045).
            const Type& self = function->m_Parameters[0].m_Type;
            const auto k_Flag = m_FlagReceivers.find(e->NodeId());
            Expression(e->m_Args[0], k_Flag != m_FlagReceivers.end() ? std::optional<Type>{k_Flag->second}
                                     : self.m_Form == Type::Form::Named && self.Numeric() ? std::optional<Type>{self}
                                                                                          : std::optional<Type>{});
            if (Aborted())
            {
                return;
            }
        }
        else if (k_Instance)
        {
            {
                const struct MetaRecvGuard
                {
                    bool& m_Flag;
                    bool m_Prev;
                    ~MetaRecvGuard()
                    {
                        m_Flag = m_Prev;
                    }
                } k_Guard{m_AllowMetaReceiver, m_AllowMetaReceiver};
                m_AllowMetaReceiver = true;
                Expression(e->m_Args[0]);
            }
            if (Aborted())
            {
                return;
            }
            // R9: a reference to an interface reference (`if let r = &mut self.hook` over
            // `(&mut I)?`) calls through the inner one: read it in place, no move.
            while (e->m_Args[0]->m_Type.Reference() && e->m_Args[0]->m_Type.m_Element &&
                   (e->m_Args[0]->m_Type.m_Element->InterfaceReference() ||
                    IsOwnedInterfaceType(*e->m_Args[0]->m_Type.m_Element)))
            {
                auto deref = MakeExpr();
                deref->m_Kind = Expr::Kind::Dereference;
                deref->m_Span = e->m_Args[0]->m_Span;
                deref->m_Type = *e->m_Args[0]->m_Type.m_Element;
                deref->m_IsPlace = true;
                deref->m_MutablePlace =
                    e->m_Args[0]->m_Type.m_Form == Type::Form::MutableReference && !ThroughShared(*e->m_Args[0]);
                deref->m_Args.push_back(std::move(e->m_Args[0]));
                e->m_Args[0] = std::move(deref);
            }
            const Field* callee = nullptr;
            for (size_t derefSteps = 0;; ++derefSteps)
            {
                if (derefSteps > 0)
                {
                    if (e->m_Text == "as_ptr" || e->m_Text == "as_mut_ptr")
                    {
                        if (e->m_Args[0]->m_Type.Slice())
                        {
                            const bool k_Mut = e->m_Text == "as_mut_ptr";
                            if (k_Mut && e->m_Args[0]->m_Type.m_Form != Type::Form::MutableReference)
                            {
                                FailNonthrowing(m_S, "E0102", "as_mut_ptr() needs a SliceMut<T>; use as_ptr()",
                                                e->m_Span);
                                return;
                            }
                            if (e->m_Args.size() != 1 || e->m_TypeArgs)
                            {
                                FailNonthrowing(m_S, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                                return;
                            }
                            ArrayPlace(e->m_Args[0]);
                            if (Aborted())
                            {
                                return;
                            }
                            e->m_Kind = Expr::Kind::PointerMethod;
                            e->m_Type = Type::Compose(k_Mut ? Type::Form::Pointer : Type::Form::ConstPointer,
                                                      *e->m_Args[0]->m_Type.m_Element->m_Element);
                            e->m_IsPlace = false;
                            break;
                        }
                    }
                    if (const auto k_PostBuiltin = ArrayMethod(e->m_Args[0]->m_Type, e->m_Text))
                    {
                        if (e->m_TypeArgs)
                        {
                            FailNonthrowing(m_S, "E0127", "'" + e->m_Text + "' is not generic; drop the type arguments",
                                            e->m_Span);
                            return;
                        }
                        if (e->m_Text == "bytes" || e->m_Text == "byte_len")
                        {
                            if (e->m_Args.size() != 1)
                            {
                                FailNonthrowing(m_S, "E0127", e->m_Text + "() takes no arguments", e->m_Span);
                                return;
                            }
                            Dereference(e->m_Args[0]);
                            if (Aborted())
                            {
                                return;
                            }
                            e->m_Kind = Expr::Kind::Cast;
                            e->m_Type = *k_PostBuiltin;
                            break;
                        }
                        if (e->m_Text == "len")
                        {
                            if (e->m_Args.size() != 1)
                            {
                                FailNonthrowing(m_S, "E0127", "len() takes no arguments", e->m_Span);
                                return;
                            }
                            ArrayPlace(e->m_Args[0]);
                            if (Aborted())
                            {
                                return;
                            }
                            e->m_Kind = Expr::Kind::Length;
                            e->m_Type = Type{"usize"};
                            break;
                        }
                    }
                }
                if (IsOwnedInterfaceType(e->m_Args[0]->m_Type) && !e->m_Args[0]->m_Type.OwnedClosure())
                {
                    const bool k_MutRecv = !e->m_Args[0]->m_IsPlace || e->m_Args[0]->m_MutablePlace ||
                                           m_IndexPlaces.contains(e->m_Args[0]->NodeId());
                    const Type k_RecvRef =
                        Type::Compose(k_MutRecv ? Type::Form::MutableReference : Type::Form::SharedReference,
                                      *e->m_Args[0]->m_Type.m_Element);
                    function = DynMethod(k_RecvRef, e->m_Text, e->m_Span);
                    if (Aborted())
                    {
                        return;
                    }
                    break;
                }
                function = MethodOrField(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, &callee, false);
                if (Aborted())
                {
                    return;
                }
                if (function || callee)
                {
                    break;
                }
                if (derefSteps >= k_MaxDerefSteps)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "deref recursion limit (" + std::to_string(k_MaxDerefSteps) +
                                        ") reached while looking up method '" + e->m_Text + "'",
                                    e->m_Span);
                    return;
                }
                const bool k_DerefOk = TryDerefStep(e->m_Args[0], e->m_Span);
                if (Aborted())
                {
                    return;
                }
                const bool k_RawOk =
                    k_DerefOk || TryRawPointerDerefStep(e->m_Args[0], e->m_Span, "method call '" + e->m_Text + "'");
                if (Aborted())
                {
                    return;
                }
                if (!k_RawOk)
                {
                    function = MethodOrField(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, &callee, true);
                    if (Aborted())
                    {
                        return;
                    }
                    break;
                }
            }
            if (!function && !callee && e->m_Kind != Expr::Kind::MethodCall)
            {
                break;
            }
            if (callee)
            {
                // CI.3 (D-CI3-2): no method `f`, a fn-pointer field `f`: `v.f(x)` is
                // `(v.f)(x)` with the same checks (E0830 unsafe for C, arity, types).
                auto member = MakeExpr();
                member->m_Kind = Expr::Kind::Member;
                member->m_Text = e->m_Text;
                member->m_Span = e->m_Span;
                member->m_Args.push_back(std::move(e->m_Args[0]));
                MemberOfCheckedBase(member);
                if (Aborted())
                {
                    return;
                }
                e->m_Args[0] = std::move(member);
                e->m_Kind = Expr::Kind::Call;
                e->m_Text.clear();
                if (FnPointerCall(e, true) || Aborted())
                {
                    break;
                }
                // Closure-struct field was rewritten into a direct call to its generated fn
                // with `e->m_Args[0]` wrapped in Borrow/Move around the checked `member`.
                auto& wrap = e->m_Args[0];
                const Type k_ClosureType = wrap->m_Args[0]->m_Type;
                if (wrap->m_Kind == Expr::Kind::Move)
                {
                    wrap->m_Type = k_ClosureType;
                    RecordPartialMove(*wrap->m_Args[0]);
                }
                else
                {
                    const bool k_Mut = wrap->m_Text == "&mut";
                    if (k_Mut && !wrap->m_Args[0]->m_MutablePlace)
                    {
                        FailNonthrowing(m_S, "E0104", "an exclusive borrow requires a mutable place", wrap->m_Span);
                        return;
                    }
                    wrap->m_Type = Type::Compose(k_Mut ? Type::Form::MutableReference : Type::Form::SharedReference,
                                                 k_ClosureType);
                }
                if (Aborted())
                {
                    return;
                }
                function = FindFunction(e->m_Text, e->m_Span);
                if (Aborted())
                {
                    return;
                }
                // Generated closure fn is a top-level fn taking env as arg 0 (not a method receiver).
                // Skip the `function && !function->m_Receiver` associated-fn error below.
                goto check_resolved_call;
            }
            if (function && !function->m_Receiver)
            {
                if (m_Module.m_LanguageMode == LanguageMode::Beta2026)
                {
                    Type base = e->m_Args.empty() ? Type{} : e->m_Args[0]->m_Type;
                    while ((base.Reference() || base.m_Form == Type::Form::Owner) && base.m_Element)
                    {
                        base = *base.m_Element;
                    }
                    const std::string k_TypeName = FormatBetaTypeName(base);
                    if (!k_TypeName.empty())
                    {
                        FailNonthrowing(m_S, "E0102",
                                        "associated function '" + k_TypeName + "::" + e->m_Text +
                                            "' cannot be called on a value; call '" + k_TypeName + "::" + e->m_Text +
                                            "(...)'",
                                        e->m_Span);
                    }
                    else
                    {
                        FailNonthrowing(m_S, "E0102",
                                        "associated function '" + e->m_Text +
                                            "' cannot be called on a value; call it with 'Type::" + e->m_Text +
                                            "(...)'",
                                        e->m_Span);
                    }
                }
                else
                {
                    FailNonthrowing(m_S, "E0102", "a factory/static method requires a type-qualified call", e->m_Span);
                }
                return;
            }
        }
        else
        {
            function = FindFunction(e->m_Text, e->m_Span);
            if (Aborted())
            {
                return;
            }
            if (const auto* param = StaticBoundParam(e->m_Text);
                param && function && function->m_LinkName.starts_with("agni_bound$"))
            {
                e->m_CastType = param->m_Type; // R4-1: lowering picks T's fn per instance
            }
        }
    check_resolved_call:
        if (!function)
        {
            if (k_Instance)
            {
                ProbeMember(m_Program, m_Unit, e->m_Args[0]->m_Type, e->m_Text);
                if (m_Unit.m_Imports.contains(e->m_Text))
                {
                    RecordThreadStop(m_S, MissingName(m_S, DiagnosticRules::k_UnknownFunction, e->m_Text, e->m_Span,
                                                      "unknown function '" + e->m_Text + "'", "resolve-function"));
                    return;
                }
            }
            else
            {
                ProbeName(m_Program, m_Unit, m_Scopes, m_Symbols, e->m_Text);
            }
            FailLookup(m_Program, m_Unit, e->m_Text, e->m_Span, MissingLookup::Function);
            return;
        }
        const bool k_IsMetaStd = m_Program.BuiltinFamily(*function) == BuiltinFamily::Meta;
        const bool k_MetaFieldBuiltin = k_IsMetaStd && function->m_Name.starts_with("Field.");
        const bool k_MetaVariantBuiltin = k_IsMetaStd && function->m_Name.starts_with("Variant.");
        const bool k_MetaMethodBuiltin = k_IsMetaStd && function->m_Name.starts_with("Method.");
        const bool k_MetaTypeBuiltin = k_IsMetaStd && function->m_Name.starts_with("Type.");
        if (k_Instance && !e->m_Args.empty() && e->m_Args[0]->m_Kind == Expr::Kind::Name &&
            m_ConstForSymbols.contains(e->m_Args[0]->m_Symbol))
        {
            const ConstForHandle k_HandleKind = m_ConstForSymbols.at(e->m_Args[0]->m_Symbol);
            if (k_HandleKind == ConstForHandle::Variant)
            {
                if (!k_MetaVariantBuiltin)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "only `meta::Variant` methods may be called on a `meta::variants` "
                                    "loop handle",
                                    e->m_Span);
                    return;
                }
                if (function->m_Name == "Variant.fields")
                {
                    FailNonthrowing(m_S, "E0805",
                                    "'v.fields()' can only appear as the iterable of a `const for` statement",
                                    e->m_Span);
                    return;
                }
            }
            else if (k_HandleKind == ConstForHandle::Method)
            {
                if (!k_MetaMethodBuiltin)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "only `meta::Method` methods may be called on a `meta::methods` "
                                    "loop handle",
                                    e->m_Span);
                    return;
                }
                if (function->m_Name == "Method.match_fn0" || function->m_Name == "Method.match_fn1" ||
                    function->m_Name == "Method.match_fn2")
                {
                    FailNonthrowing(m_S, "E0805",
                                    "'m.match_fn*()' can only appear as the iterable of a `const for` "
                                    "statement",
                                    e->m_Span);
                    return;
                }
            }
            else
            {
                if (!k_MetaFieldBuiltin)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "only `meta::Field` methods may be called on a `const for` loop handle", e->m_Span);
                    return;
                }
                const bool k_IsInVariant =
                    function->m_Name == "Field.get_in" || function->m_Name == "Field.get_mut_in" ||
                    function->m_Name == "Field.get_if_in" || function->m_Name == "Field.get_mut_if_in";
                const bool k_IsStructPlace = function->m_Name == "Field.get" || function->m_Name == "Field.get_mut" ||
                                             function->m_Name == "Field.get_if" ||
                                             function->m_Name == "Field.get_mut_if";
                if (k_HandleKind == ConstForHandle::StructField && k_IsInVariant)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "`meta::" + function->m_Name +
                                        "` is only valid on enum variant payload fields; use `get` / "
                                        "`get_mut` for struct fields",
                                    e->m_Span);
                    return;
                }
                if (k_HandleKind == ConstForHandle::VariantField && k_IsStructPlace)
                {
                    FailNonthrowing(m_S, "E0805",
                                    "`meta::" + function->m_Name +
                                        "` is only valid on struct fields; use `get_in` / `get_mut_in` "
                                        "for enum variant payload fields",
                                    e->m_Span);
                    return;
                }
            }
        }
        if (k_MetaFieldBuiltin)
        {
            if (!k_Instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !m_ConstForSymbols.contains(e->m_Args[0]->m_Symbol) ||
                (m_ConstForSymbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::StructField &&
                 m_ConstForSymbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::VariantField))
            {
                FailNonthrowing(m_S, "E0805",
                                "`meta::Field` methods must be called directly on the `const for` loop handle",
                                e->m_Span);
                return;
            }
        }
        else if (k_MetaVariantBuiltin)
        {
            if (!k_Instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !m_ConstForSymbols.contains(e->m_Args[0]->m_Symbol) ||
                m_ConstForSymbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::Variant)
            {
                FailNonthrowing(m_S, "E0805",
                                "`meta::Variant` methods must be called directly on the `const for` loop "
                                "handle",
                                e->m_Span);
                return;
            }
        }
        else if (k_MetaMethodBuiltin)
        {
            if (!k_Instance || e->m_Args.empty() || e->m_Args[0]->m_Kind != Expr::Kind::Name ||
                !m_ConstForSymbols.contains(e->m_Args[0]->m_Symbol) ||
                m_ConstForSymbols.at(e->m_Args[0]->m_Symbol) != ConstForHandle::Method)
            {
                FailNonthrowing(m_S, "E0805",
                                "`meta::Method` methods must be called directly on the `const for` loop handle",
                                e->m_Span);
                return;
            }
        }
        else if (k_MetaTypeBuiltin)
        {
            // `Type.{annotation,has,name}` are `@runtime::builtin` methods handled inline.
        }
        else
        {
            RefuseBuiltinReference(*function, e->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        m_Links.IndexCall(*e, *function, k_Instance);
        auto& f = *function;
        if (const auto k_Info = FindDeprecation(f.m_Annotations))
        {
            Span useSpan = e->m_Span;
            if (k_Instance && !e->m_Args.empty() && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End)
            {
                const Span k_M = MemberAfter(m_S.m_Text, e->m_Args[0]->m_Span.m_End);
                if (k_M.m_End > k_M.m_Start)
                {
                    useSpan = k_M;
                }
            }
            else if (!k_Instance && f.m_MethodType && (e->m_OwnerTypeArgs || (e->m_TypeArgs && e->m_TypeArgsOnType)))
            {
                const Span k_M = m_Links.OnTypeMember(e->m_Span, f.m_Name.substr(f.m_Name.rfind('.') + 1));
                if (k_M.m_End > k_M.m_Start)
                {
                    useSpan = k_M;
                }
            }
            EmitDeprecationWarning(m_Program, m_Unit, m_S, useSpan, f.m_Name, *k_Info, &f);
        }
        if (f.m_UnsafeFunction && m_UnsafeDepth == 0)
        {
            RecordStop(m_S,
                       DiagnosticRules::Error(m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                                              "call to unsafe function '" + e->m_Text +
                                                  "' requires an `unsafe { }` block (the caller upholds its contract)",
                                              "unsafe-operation",
                                              "Verify the operation's safety requirements before introducing an unsafe "
                                              "block."));
            return;
        }
        TargetFeatureUse(f, e->m_Span, "call to");
        if (Aborted())
        {
            return;
        }
        e->m_LinkName = f.m_LinkName;
        e->m_DynInterface = f.m_DynInterface;
        e->m_DynSlot = f.m_DynSlot;
        e->m_BoundInterface = f.m_BoundInterface;
        e->m_BoundArguments = f.m_BoundArguments;
        e->m_BorrowSource = f.m_BorrowSource;
        e->m_BorrowField = f.m_BorrowField;
        e->m_BorrowCarried = f.m_BorrowCarried;
        e->m_BorrowSourcesMore = f.m_BorrowSourcesMore;
        e->m_FreshLoan = f.m_FreshLoan;
        e->m_CarriedView = f.m_CarriedView;
        e->m_StoreInto = f.m_StoreInto;
        e->m_StoreResult = f.m_StoreResult;
        e->m_ScopedSpawn = f.m_ScopedSpawn;
        const bool k_BetaDefaults = m_Module.m_LanguageMode == LanguageMode::Beta2026 && !f.m_CVariadic &&
                                    !f.m_DynInterface && !f.m_BoundInterface && HasParameterDefaults(f);
        if (!k_BetaDefaults && !f.m_Parameters.empty() && f.m_Parameters.back().m_Params &&
            e->m_Args.size() + 1 >= f.m_Parameters.size())
        {
            ParamsArguments(e, f);
            if (Aborted())
            {
                return;
            }
        }
        else if (!k_BetaDefaults && !f.m_Parameters.empty() &&
                 m_Program.IsLangItem(LangItem::Caller, f.m_Parameters.back().m_Type) &&
                 e->m_Args.size() + 1 == f.m_Parameters.size())
        {
            e->m_Args.push_back(MakeCaller(e->m_Span, f.m_Parameters.back().m_Type));
        }
        if (f.m_CVariadic && e->m_Args.size() > f.m_Parameters.size())
        {
            // H9.1a (spec 14): the fixed arguments as usual, the rest by E0870.
            for (size_t i = 0; i < f.m_Parameters.size(); ++i)
            {
                SiteExpression(e->m_Args[i], f.m_Parameters[i].m_Type, &f, i);
                if (Aborted())
                {
                    return;
                }
            }
            for (size_t i = f.m_Parameters.size(); i < e->m_Args.size(); ++i)
            {
                VariadicArgument(e->m_Args[i]);
                if (Aborted())
                {
                    return;
                }
            }
            e->m_Type = f.m_Result;
            e->m_Kind = Expr::Kind::Call;
            e->m_Terminates = f.m_NeverResult;
            break;
        }
        if (m_Module.m_LanguageMode == LanguageMode::Beta2026 && !f.m_CVariadic)
        {
            bool arityFailed = false;
            const bool k_Ok = BindAndExpandCallDefaults(
                *e, f, e->m_Text, k_Instance, k_BetaDefaults, f.m_Generics.empty(),
                [&](const std::string& msg, Span errSpan)
                {
                    arityFailed = true;
                    if (k_BetaDefaults &&
                        (e->m_Args.size() < RequiredParameterCount(f) || e->m_Args.size() > f.m_Parameters.size()))
                    {
                        ProbeArguments(e, k_Instance);
                        if (Aborted())
                        {
                            return;
                        }
                    }
                    FailNonthrowing(m_S, "E0102", msg, errSpan);
                },
                [this](const Expr& node)
                {
                    InvalidateHintTree(node);
                });
            if (!k_Ok || arityFailed || Aborted())
            {
                return;
            }
        }
        if (!k_BetaDefaults && e->m_Args.size() != f.m_Parameters.size())
        {
            ProbeArguments(e, k_Instance);
            if (Aborted())
            {
                return;
            }
            FailNonthrowing(m_S, "E0102",
                            "wrong argument count for '" + e->m_Text + "'" +
                                (f.m_CVariadic ? " (expected at least " + std::to_string(f.m_Parameters.size()) + ")"
                                               : std::string()),
                            e->m_Span);
            return;
        }
        Type resultType = f.m_Result;
        if ((e->m_TypeArgs || e->m_OwnerTypeArgs) && f.m_Generics.empty())
        {
            const Span k_ErrSpan = e->m_TypeArgs ? GenericNameSpan(m_S, *e)
                                                 : Span{e->m_OwnerTypeArgs->front().m_Span.m_Start,
                                                        e->m_OwnerTypeArgs->back().m_Span.m_End};
            FailNonthrowing(m_S, "E0102", "'" + e->m_Text + "' is not generic; drop the type arguments", k_ErrSpan);
            return;
        }
        if (!f.m_Generics.empty())
        {
            // D115: the body checked once at its definition; the call binds each type
            // parameter (explicit, expected type, arguments) and checks its bounds.
            const bool k_OuterOperator = m_GenericOperator;
            m_GenericOperator = k_FromOperator;
            resultType = GenericCall(e, f, expected, k_Instance);
            m_GenericOperator = k_OuterOperator;
            if (Aborted())
            {
                return;
            }
            if (k_MetaFieldBuiltin && (f.m_Name == "Field.annotation" || f.m_Name == "Field.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 3)
            {
                ValidateMetaAnnotationType(e->m_InstanceCall->m_Args[2], e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            if (k_MetaVariantBuiltin && (f.m_Name == "Variant.annotation" || f.m_Name == "Variant.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2)
            {
                ValidateMetaAnnotationType(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            if (k_MetaMethodBuiltin && (f.m_Name == "Method.annotation" || f.m_Name == "Method.has") &&
                e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2)
            {
                ValidateMetaAnnotationType(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            if (k_MetaMethodBuiltin && f.m_Name == "Method.as_fn" && e->m_InstanceCall &&
                e->m_InstanceCall->m_Args.size() >= 2)
            {
                const Type& fArg = e->m_InstanceCall->m_Args[1];
                if (!TypeMentionsParameter(fArg) && fArg.m_Form != Type::Form::FnPointer)
                {
                    FailNonthrowing(m_S, "E0102",
                                    "`meta::Method.as_fn<F>()` requires a function pointer type `fn(..): R`",
                                    e->m_Span);
                    return;
                }
            }
            if (k_MetaTypeBuiltin && (f.m_Name == "Type.annotation" || f.m_Name == "Type.has") && e->m_InstanceCall &&
                e->m_InstanceCall->m_Args.size() >= 2)
            {
                ValidateMetaAnnotationType(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            const auto k_Role = m_Program.ReflectRole(*function);
            if (e->m_InstanceCall && e->m_InstanceCall->m_Args.size() >= 2 &&
                (k_Role == ReflectRole::Annotation || k_Role == ReflectRole::VariantAnnotation ||
                 k_Role == ReflectRole::Has))
            {
                if (k_Role == ReflectRole::VariantAnnotation)
                {
                    const Type& enumArg = e->m_InstanceCall->m_Args[0];
                    if (!TypeMentionsParameter(enumArg) && !IsMetaEnum(m_Program, enumArg))
                    {
                        FailNonthrowing(m_S, "E0102",
                                        "type " + DisplayType(enumArg) + " is not an enum (expected an `enum`)",
                                        e->m_Span);
                        return;
                    }
                }
                ValidateMetaAnnotationType(e->m_InstanceCall->m_Args[1], e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            // R8.3 (S1): the closure literal `thread::scope` runs is a scope body (a closure
            // value from elsewhere is not: it may run under another scope). R8.7: the body is
            // the last argument (`Pool.scope` has the pool first).
            if (f.m_ScopeEntry && !e->m_Args.empty() && e->m_Args.back()->m_Kind == Expr::Kind::Initializer &&
                e->m_Args.back()->m_Type.m_Form == Type::Form::Named)
            {
                if (const auto k_Env = m_Program.m_Structures->find(e->m_Args.back()->m_Type.m_Name.Str());
                    k_Env != m_Program.m_Structures->end() && k_Env->second->m_Closure)
                {
                    auto& closure = *k_Env->second->m_Closure;
                    const size_t k_ExpectedParams =
                        (!closure.m_Parameters.empty() && closure.m_Parameters[0].m_Name == "$env") ? 2 : 1;
                    if (closure.m_Parameters.size() == k_ExpectedParams &&
                        closure.m_Parameters.back().m_Type.m_Form == Type::Form::SharedReference &&
                        closure.m_Parameters.back().m_Type.m_Element &&
                        closure.m_Parameters.back().m_Type.m_Element->m_Form == Type::Form::Named)
                    {
                        closure.m_ScopeBody = true;
                    }
                }
            }
        }
        else
        {
            for (size_t i = 0; i < e->m_Args.size(); ++i)
            {
                if (k_Instance && i == 0)
                {
                    Receiver(e->m_Args[i], f.m_Parameters[i].m_Type);
                }
                else if (k_FromOperator && f.m_Parameters[i].m_Type.Reference())
                {
                    // `a == b` passes `b` as `&b` (ops::Eq takes `other: &Self`).
                    // An already borrowed `b: &V` takes no pointee hint.
                    const auto k_Given = Hint(e->m_Args[i]);
                    if (Aborted())
                    {
                        return;
                    }
                    if (k_Given && k_Given->Reference())
                    {
                        Expression(e->m_Args[i]);
                    }
                    else
                    {
                        Expression(e->m_Args[i], *f.m_Parameters[i].m_Type.m_Element);
                    }
                    if (Aborted())
                    {
                        return;
                    }
                    Receiver(e->m_Args[i], f.m_Parameters[i].m_Type);
                }
                else
                {
                    SiteExpression(e->m_Args[i], f.m_Parameters[i].m_Type, &f, i);
                }
                if (Aborted())
                {
                    return;
                }
            }
        }
        if (m_UnsafeDepth == 0 && e->m_Args.size() > 1 && !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self")
        {
            // D589: a safe write of a Linear value into a never-dropped Uninit would be a
            // safe forget (D584). Checked on the resolved function, so the method form
            // (`u.write(v)`) and the path form (`Uninit<T>.write(&mut u, v)`) both hit it.
            // SA.6 slice 3: keyed on the receiver's never-drop marker (the Uninit lang
            // item) and a by-value Linear argument, not on the name `Uninit.write`.
            const Type* base = &e->m_Args[0]->m_Type;
            while (base->Reference() || base->m_Form == Type::Form::Owner)
            {
                base = base->m_Element.get();
            }
            bool storesLinear = false;
            if (base->m_Traits && base->m_Traits->m_NeverDrops)
            {
                std::optional<std::unordered_set<std::string_view>> seen;
                storesLinear =
                    std::any_of(e->m_Args.begin() + 1, e->m_Args.end(),
                                [&](const E& arg)
                                {
                                    return !arg->m_Type.Reference() &&
                                           (HoldsLinear(arg->m_Type, seen) || arg->m_Type.ContainsReleasedLinear());
                                });
            }
            if (storesLinear)
            {
                std::string message = "'";
                message += f.m_Name;
                message += "' of a value that may hold a Linear value requires an "
                           "`unsafe { }` block (the ";
                message += "Uninit never drops it; assume_init must take it out)";
                RecordStop(m_S, DiagnosticRules::Error(m_S, DiagnosticRules::k_MissingUnsafe, e->m_Span,
                                                       std::move(message), "unsafe-operation",
                                                       "Verify the operation's safety requirements before introducing "
                                                       "an unsafe block."));
                return;
            }
        }
        if (!f.m_AsyncFunction && resultType.m_Form == Type::Form::Result &&
            !m_Program.m_Enumerations->contains(resultType.m_Name))
        {
            resultType = ResolveResultShape(m_Program, m_Unit, resultType, e->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        e->m_Type = !f.m_AsyncFunction ? resultType
                    : f.m_Generics.empty() || !e->m_InstanceCall
                        ? EnsureAsyncOperation(m_Program, m_Unit, m_S, f)
                        : InstantiateAsyncOperation(m_Program, m_Unit, m_S, f, e->m_InstanceCall->m_Args, e->m_Span);
        if (Aborted())
        {
            return;
        }
        e->m_Kind = Expr::Kind::Call;
        // H2.1d: a call to a `never` fn has no value (void) and ends reachability.
        e->m_Terminates = f.m_NeverResult;
        if (k_MetaTypeBuiltin && !e->m_Args.empty())
        {
            const auto k_Recv = m_Program.m_Structures->find(e->m_Args[0]->m_Type.m_Name.Str());
            if (k_Recv != m_Program.m_Structures->end() && !k_Recv->second->m_InstanceArgs.empty())
            {
                const Type& target = k_Recv->second->m_InstanceArgs[0];
                if (f.m_Name == "Type.name" && !TypeMentionsParameter(target))
                {
                    FoldMetaTypeQuery(e, f.m_Name, target, nullptr);
                }
                else if ((f.m_Name == "Type.annotation" || f.m_Name == "Type.has") && e->m_InstanceCall &&
                         e->m_InstanceCall->m_Args.size() >= 2)
                {
                    const Type& ann = e->m_InstanceCall->m_Args[1];
                    if (!TypeMentionsParameter(target) && !TypeMentionsParameter(ann) && m_UserAnnotationsChecked)
                    {
                        FoldMetaTypeQuery(e, f.m_Name, target, &ann);
                    }
                }
            }
        }
        break;
    }
    case Expr::Kind::Cast:
    {
        Expression(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        e->m_Type = ResolveLocalType(m_Program, m_Unit, m_Scopes, e->m_CastType, e->m_Span);
        if (Aborted())
        {
            return;
        }
        {
            // R6a.7 slice 3 (spec 14): no unchecked `as` into or out of a c enum, nor from
            // one into a closed enum: E.from_raw(v) / e.raw() (+ a validating match).
            const auto* from = DistinctStructure(m_Program, e->m_Args[0]->m_Type);
            const auto* to = DistinctStructure(m_Program, e->m_Type);
            if ((from && from->m_CEnum) || (to && to->m_CEnum))
            {
                FailNonthrowing(m_S, "E0605",
                                "'as' does not convert a c enum; use " +
                                    std::string(to && to->m_CEnum ? to->m_Name + ".from_raw(v)" : "e.raw()") +
                                    " (a closed enum needs a validating match)",
                                e->m_Span);
                return;
            }
            const auto* fromBacked = BackedEnumeration(m_Program, e->m_Args[0]->m_Type);
            const auto* toBacked = BackedEnumeration(m_Program, e->m_Type);
            if (fromBacked || toBacked)
            {
                FailNonthrowing(m_S, "E0605",
                                "'as' does not convert an integer-backed enum; use " +
                                    std::string(toBacked ? toBacked->m_Name + ".from_raw(v)" : "e.raw()"),
                                e->m_Span);
                return;
            }
        }
        if (IsOwnedInterfaceType(e->m_Type) && !e->m_Type.OwnedClosure())
        {
            auto inner = std::move(e->m_Args[0]);
            if (inner->m_Type == e->m_Type)
            {
                e = std::move(inner);
                break;
            }
            if (inner->m_Type.m_Form != Type::Form::Owner)
            {
                FailNonthrowing(m_S, "E0102",
                                "converting to '" + Display(e->m_Type) + "' requires an owned value ('new ... as " +
                                    Display(e->m_Type) + "')",
                                e->m_Span);
                return;
            }
            OwnedInterfaceCoercion(inner, e->m_Type);
            if (Aborted())
            {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->m_Type.InterfaceReference() && !e->m_Type.m_Element->FnInterface())
        {
            auto inner = std::move(e->m_Args[0]);
            Coerce(inner, e->m_Type);
            if (Aborted())
            {
                return;
            }
            e = std::move(inner);
            break;
        }
        if (e->m_Type.Simd() || e->m_Args[0]->m_Type.Simd())
        {
            // H7.3 (spec SIMD rule 4): `v as Simd<U, N>` converts lane by lane with the
            // scalar `as` rules (checked per lane); another lane count is no conversion.
            const auto& from = e->m_Args[0]->m_Type;
            if (!e->m_Type.Simd() || !from.Simd() || from.m_Length != e->m_Type.m_Length)
            {
                FailNonthrowing(m_S, "E0102",
                                "'as' converts a Simd only to a Simd of the same lane count; found `" +
                                    DisplayType(from) + "` as `" + DisplayType(e->m_Type) +
                                    "` (memory::bitcast reinterprets bits)",
                                e->m_Span);
                return;
            }
            break;
        }
        if (e->m_Type.Character())
        {
            FailNonthrowing(m_S, "E0102", "'as char' is not a conversion; use char.from_u32(x): char?", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Type.Character() && !e->m_Type.Integer())
        {
            FailNonthrowing(m_S, "E0102", "a char converts only to integer types with 'as'", e->m_Span);
            return;
        }
        if (!e->m_Type.Numeric() || !(e->m_Args[0]->m_Type.Numeric() || e->m_Args[0]->m_Type.Character()))
        {
            FailNonthrowing(m_S, "E0102", "'as' requires numeric types", e->m_Span);
            return;
        }
        if (e->m_Args[0]->m_Constant)
        {
            const auto k_Value = *e->m_Args[0]->m_Constant;
            if (e->m_Type.Floating())
            {
                // D51: an integer that rounds to +-inf as f32 (|v| >= 2^128 - 2^103, only
                // u128 reaches it) is out of range, as f64 -> f32 overflow is.
                if (e->m_Type.m_Name == "f32" && (k_Value >= F32OverflowInteger() || k_Value <= -F32OverflowInteger()))
                {
                    FailNonthrowing(m_S, "E0501", "constant integer-to-float cast is out of range", e->m_Span);
                    return;
                }
                e->m_FloatingConstant = IntegerToFloating(k_Value, e->m_Type);
                if (e->m_Type.Half() && std::isinf(*e->m_FloatingConstant))
                {
                    FailNonthrowing(m_S, "E0501", "constant integer-to-float cast is out of range", e->m_Span);
                    return;
                }
            }
            else
            {
                if (k_Value < Minimum(e->m_Type) || k_Value > Maximum(e->m_Type))
                {
                    FailNonthrowing(m_S, "E0501", "constant checked cast is out of range", e->m_Span);
                    return;
                }
                e->m_Constant = k_Value;
            }
        }
        else if (const auto k_FloatVal = e->m_Args[0]->m_FloatingConstant)
        {
            const double k_Value = *k_FloatVal;
            if (e->m_Type.Integer())
            {
                if (!FloatingInIntegerRange(k_Value, e->m_Type))
                {
                    FailNonthrowing(m_S, "E0501", "constant float-to-integer cast is non-finite or out of range",
                                    e->m_Span);
                    return;
                }
                e->m_Constant = static_cast<Wide>(k_Value);
            }
            else
            {
                if (e->m_Type.m_Name == "f16" || e->m_Type.m_Name == "bf16")
                {
                    // IEEE-754 RNE overflow midpoints (exact in f64), matching NumericOperations.cpp.
                    const double k_Overflow = e->m_Type.m_Name == "f16" ? 65520.0 : 0x1.ffp127;
                    if (std::isfinite(k_Value) && std::abs(k_Value) >= k_Overflow)
                    {
                        FailNonthrowing(m_S, "E0501", "constant floating cast is out of range", e->m_Span);
                        return;
                    }
                }
                else if (e->m_Type.m_Name == "f32" && std::isfinite(k_Value) &&
                         std::abs(k_Value) > static_cast<double>(std::numeric_limits<float>::max()))
                {
                    FailNonthrowing(m_S, "E0501", "constant floating cast is out of range", e->m_Span);
                    return;
                }
                e->m_FloatingConstant = RoundFloating(k_Value, e->m_Type);
            }
        }
        break;
    }
    case Expr::Kind::Unary:
    {
        if (e->m_Text != "!" && OperatorCall(e, expected))
        {
            break; // R4c c7: ops::Neg / ops::BitNot on a user type
        }
        if (Aborted())
        {
            return;
        }
        Type target;
        if (e->m_Text == "!")
        {
            target = Type{"bool"};
        }
        else if (expected && expected->Numeric())
        {
            target = *expected;
        }
        else
        {
            const auto k_OpHint = Hint(e->m_Args[0]);
            if (Aborted())
            {
                return;
            }
            target = k_OpHint.value_or(Type{IsFloatingLiteral(e->m_Args[0]) ? "f64" : "i32"});
        }
        if (e->m_Text == "-" && e->m_Args[0]->m_Kind == Expr::Kind::Integer &&
            e->m_Args[0]->m_Literal == Expr::Literal::Number && target.Integer())
        {
            e->m_Type = target;
            e->m_Constant = Integer(*e->m_Args[0], target, true);
            if (Aborted())
            {
                return;
            }
            e->m_Args[0]->m_Type = std::move(target);
            break;
        }
        Expression(e->m_Args[0], target);
        if (Aborted())
        {
            return;
        }
        e->m_Type = e->m_Args[0]->m_Type;
        if (e->m_Type.Simd())
        {
            // H7.3 (spec SIMD rule 3): lane-wise `-` (checked on integer lanes), `-%` and
            // `~` (integer lanes).
            const Type& lane = *e->m_Type.m_Element;
            if (e->m_Text == "!" || ((e->m_Text == "~" || e->m_Text == "-%") && !lane.Integer()))
            {
                FailNonthrowing(m_S, "E0102",
                                "operator '" + e->m_Text + "' does not apply to `" + DisplayType(e->m_Type) + "` lanes",
                                e->m_Span);
                return;
            }
            break;
        }
        if (e->m_Text == "!" && e->m_Type.m_Name != "bool")
        {
            FailNonthrowing(m_S, "E0102", "logical negation requires bool", e->m_Span);
            return;
        }
        if (e->m_Text != "!" && e->m_Text != "-%" && !e->m_Type.Numeric())
        {
            FailNonthrowing(m_S, "E0102", "numeric unary operator requires a number", e->m_Span);
            return;
        }
        if (e->m_Text == "~" && !e->m_Type.Integer())
        {
            FailNonthrowing(m_S, "E0102", "bitwise complement requires an integer", e->m_Span);
            return;
        }
        if (e->m_Text == "~")
        {
            // Post-typing check only (never alters any type or value): reject implicit
            // widening of a narrower unsigned operand below `~` because `widen(~x) != ~widen(x)`.
            std::optional<Type> widenedFrom;
            bool sawConcreteAtTarget = false;
            const auto k_Walk = [&](this const auto& self, const E& node) -> void
            {
                if (!node)
                {
                    return;
                }
                if (node->m_Kind == Expr::Kind::Integer && node->m_Literal == Expr::Literal::Number)
                {
                    return;
                }
                if (node->m_Kind == Expr::Kind::Cast && node->m_Args.size() == 1 && node->m_Args[0] &&
                    node->m_Span.m_Start == node->m_Args[0]->m_Span.m_Start &&
                    node->m_Span.m_End == node->m_Args[0]->m_Span.m_End)
                {
                    const Type& from = node->m_Args[0]->m_Type;
                    if (from.Integer() && !from.SignedInt() && Widens(from, node->m_Type))
                    {
                        if (!widenedFrom || Widens(*widenedFrom, from))
                        {
                            widenedFrom = from;
                        }
                    }
                    return;
                }
                if (node->m_Kind == Expr::Kind::Unary &&
                    (node->m_Text == "~" || node->m_Text == "-" || node->m_Text == "-%" || node->m_Text == "+") &&
                    node->m_Args.size() == 1)
                {
                    self(node->m_Args[0]);
                    return;
                }
                if (node->m_Kind == Expr::Kind::Binary && node->m_Args.size() == 2)
                {
                    if (node->m_Text == "??" && node->m_Args[0] && node->m_Args[0]->m_Kind == Expr::Kind::Null)
                    {
                        self(node->m_Args[1]);
                        return;
                    }
                    if (node->m_Text == "<<" || node->m_Text == ">>")
                    {
                        self(node->m_Args[0]);
                        return;
                    }
                    if (node->m_Text == "+" || node->m_Text == "-" || node->m_Text == "*" || node->m_Text == "/" ||
                        node->m_Text == "%" || node->m_Text == "+%" || node->m_Text == "-%" || node->m_Text == "*%" ||
                        node->m_Text == "&" || node->m_Text == "|" || node->m_Text == "^")
                    {
                        self(node->m_Args[0]);
                        self(node->m_Args[1]);
                        return;
                    }
                }
                if (node->m_Kind == Expr::Kind::Match)
                {
                    for (const auto& arm : node->m_Arms)
                    {
                        if (arm && arm->m_Expr)
                        {
                            self(arm->m_Expr);
                        }
                    }
                    return;
                }
                if (node->m_Type == e->m_Type)
                {
                    sawConcreteAtTarget = true;
                }
            };
            k_Walk(e->m_Args[0]);
            if (widenedFrom && !sawConcreteAtTarget)
            {
                FailNonthrowing(m_S, "E0102",
                                "cannot implicitly widen bitwise complement '~' from '" + DisplayType(*widenedFrom) +
                                    "' to '" + DisplayType(e->m_Type) + "'; write '(~x) as " + DisplayType(e->m_Type) +
                                    "' to zero-extend after inverting or '~(x as " + DisplayType(e->m_Type) +
                                    ")' to widen before inverting",
                                e->m_Span);
                return;
            }
        }
        if (e->m_Text == "-%" && !e->m_Type.Integer())
        {
            FailNonthrowing(m_S, "E0102", "wrapping operator requires integers", e->m_Span);
            return;
        }
        if (const auto k_FloatVal = e->m_Args[0]->m_FloatingConstant)
        {
            e->m_FloatingConstant = e->m_Text == "-" ? -*k_FloatVal : *k_FloatVal;
        }
        if (e->m_Args[0]->m_Constant)
        {
            Wide v = *e->m_Args[0]->m_Constant;
            if (e->m_Text == "-" || e->m_Text == "-%")
            {
                v = Fold(e->m_Text, 0, v, e->m_Type, e->m_Span);
                if (Aborted())
                {
                    return;
                }
            }
            else if (e->m_Text == "!")
            {
                v = !v;
            }
            else if (e->m_Text == "~")
            {
                using UWide = Agni::UnsignedWide;
                const auto k_Not = static_cast<UWide>(~static_cast<UWide>(v));
                v = e->m_Type.SignedInt() ? static_cast<Wide>(k_Not)
                                          : static_cast<Wide>(k_Not & static_cast<UWide>(Maximum(e->m_Type)));
            }
            e->m_Constant = v;
        }
        break;
    }
    case Expr::Kind::Binary:
    {
        const auto& op = e->m_Text;
        if (op == "+" && (e->m_Interpolation || TextOperand(*e->m_Args[0]) || TextOperand(*e->m_Args[1])))
        {
            ConcatenateText(e);
            break;
        }
        if (op == "??")
        {
            bool fallbackChecked = false;
            if (e->m_Args[0]->m_Kind == Expr::Kind::Null)
            {
                auto payload = expected;
                if (!payload)
                {
                    Expression(e->m_Args[1]);
                    if (Aborted())
                    {
                        return;
                    }
                    fallbackChecked = true;
                    payload = e->m_Args[1]->m_Type;
                }
                if (payload->m_Name == "void")
                {
                    FailNonthrowing(m_S, "E0102", "null-default requires a payload value", e->m_Span);
                    return;
                }
                Expression(e->m_Args[0], Type::Compose(Type::Form::Optional, *payload));
            }
            else
            {
                Expression(e->m_Args[0]);
            }
            if (Aborted())
            {
                return;
            }
            if (e->m_Args[0]->m_Type.m_Form != Type::Form::Optional)
            {
                FailNonthrowing(m_S, "E0102", "null-default left operand must be optional", e->m_Args[0]->m_Span);
                return;
            }
            e->m_Type = *e->m_Args[0]->m_Type.m_Element;
            if (!fallbackChecked)
            {
                Expression(e->m_Args[1], e->m_Type);
                if (Aborted())
                {
                    return;
                }
            }
            break;
        }
        if ((op == "==" || op == "!=") &&
            (e->m_Args[0]->m_Kind == Expr::Kind::Null || e->m_Args[1]->m_Kind == Expr::Kind::Null))
        {
            const size_t k_ValueIndex = e->m_Args[0]->m_Kind == Expr::Kind::Null ? 1 : 0;
            Expression(e->m_Args[k_ValueIndex]);
            if (Aborted())
            {
                return;
            }
            if (e->m_Args[k_ValueIndex]->m_Type.m_Form != Type::Form::Optional)
            {
                FailNonthrowing(m_S, "E0102", "null comparison requires an optional value", e->m_Span);
                return;
            }
            auto value = std::move(e->m_Args[k_ValueIndex]);
            InvalidateHint(e->m_Args[0].Get());
            InvalidateHint(e->m_Args[1].Get());
            e->m_Args.clear();
            e->m_Args.push_back(std::move(value));
            e->m_Kind = Expr::Kind::OptionalTest;
            e->m_Type = Type{"bool"};
            break;
        }
        if (OperatorCall(e, expected))
        {
            break; // R4c c7: a std::ops method call on a user type
        }
        if (Aborted())
        {
            return;
        }
        bool logical = op == "&&" || op == "||";
        bool compare = op == "==" || op == "!=" || op == "<" || op == "<=" || op == ">" || op == ">=";
        bool shift = op == "<<" || op == ">>";
        auto a = Hint(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        auto b = Hint(e->m_Args[1]);
        if (Aborted())
        {
            return;
        }
        // Discard hints that leak an uninstantiated callee type parameter (e.g., `make_opt(1)` -> `T?`).
        const auto k_UnboundHintParam = [&](this const auto& self, const Type& t) -> bool
        {
            if (t.m_Form == Type::Form::Parameter)
            {
                bool active = false;
                EachNamedParameter(ActiveTypeParameters(m_Program), t.m_Name.Str(),
                                   [&](const GenericParam&)
                                   {
                                       active = true;
                                   });
                return !active;
            }
            if (t.m_Element && self(*t.m_Element))
            {
                return true;
            }
            if (t.m_Error && self(*t.m_Error))
            {
                return true;
            }
            if (t.m_Params)
            {
                for (const auto& param : *t.m_Params)
                {
                    if (self(param))
                    {
                        return true;
                    }
                }
            }
            return false;
        };
        const auto k_StripOuterHint = [](const std::optional<Type>& opt) -> const Type*
        {
            if (!opt)
            {
                return nullptr;
            }
            const Type* cur = &*opt;
            while (cur->Reference() && cur->m_Element && !(cur->Slice() && cur->m_Form == Type::Form::SharedReference))
            {
                cur = cur->m_Element.get();
            }
            return cur;
        };
        const auto k_IsOptOrSliceHint = [&](const std::optional<Type>& opt) -> bool
        {
            const Type* cur = k_StripOuterHint(opt);
            return cur && (cur->m_Form == Type::Form::Optional ||
                           (cur->Slice() && cur->m_Form == Type::Form::SharedReference));
        };
        const bool k_RawOptOrSlice = k_IsOptOrSliceHint(a) || k_IsOptOrSliceHint(b);
        if (a && k_UnboundHintParam(*a))
        {
            a.reset();
        }
        if (b && k_UnboundHintParam(*b))
        {
            b.reset();
        }
        {
            // fix-distinct-eq nit: look through references like operator_call (`&D == &D`).
            auto pointee = a ? a : b;
            while (pointee && pointee->Reference())
            {
                pointee = *pointee->m_Element;
            }
            if (pointee)
            {
                if (const auto* d = DistinctStructure(m_Program, *pointee))
                {
                    DistinctCompare(e, *d, *pointee);
                    break;
                }
                if (compare && (op == "==" || op == "!="))
                {
                    if (const auto* backed = BackedEnumeration(m_Program, *pointee))
                    {
                        BackedEnumCompare(e, *backed, *pointee);
                        break;
                    }
                }
            }
        }
        if (!compare && !logical && ((a && a->Pointer()) || (b && b->Pointer())))
        {
            PointerOperator(e->m_Span);
            return;
        }
        const Type k_Fallback{IsFloatingLiteral(e->m_Args[0]) || IsFloatingLiteral(e->m_Args[1]) ? "f64" : "i32"};
        // c7 slice 5 (D738): an operand with no hint (a generic call `sum(f, f)`, result
        // `T.Output`) beside an untyped number literal is checked first and types the
        // literal (`sum(f, f) != 4.0` with f: f32 compares f32), instead of the f64 / i32
        // literal fallback.
        const auto k_Number = [&](const E& x)
        {
            return IsFloatingLiteral(x) || (x->m_Kind == Expr::Kind::Integer && x->m_Literal == Expr::Literal::Number);
        };
        const bool k_FirstNumber = k_Number(e->m_Args[0]);
        const bool k_SecondNumber = k_Number(e->m_Args[1]);
        std::array<bool, 2> checked{};
        if (!logical && !a && !b && (compare || !expected || !expected->Numeric()))
        {
            // `1 + 2 == 3.0` and `id(2) == 2.0` have no hint only because their literals
            // default later; a pre-check would default them to i32 before the float literal
            // is seen (checkable_first).
            if (k_FirstNumber != k_SecondNumber && CheckableFirst(e->m_Args[k_FirstNumber ? 1 : 0]))
            {
                const size_t k_Other = k_FirstNumber ? 1 : 0;
                Expression(e->m_Args[k_Other]);
                if (Aborted())
                {
                    return;
                }
                checked[k_Other] = true;
                const Type& preType = e->m_Args[k_Other]->m_Type;
                if (preType.Numeric() || preType.Pointer() || preType.Character() ||
                    (preType.m_Form == Type::Form::Named && preType.m_Name == "bool"))
                {
                    (k_Other == 0 ? a : b) = preType;
                }
                if (!compare && !logical && preType.Pointer())
                {
                    PointerOperator(e->m_Span);
                    return;
                }
            }
        }
        Type target = logical                                         ? Type{"bool"}
                      : (!compare && expected && expected->Numeric()) ? *expected
                                                                      : a.value_or(b.value_or(k_Fallback));
        if (!logical && !shift && a && b && a->Integer() && b->Integer() &&
            (a->SignedInt() == b->SignedInt() || Widens(*a, *b)) && b->Bits() > target.Bits())
        {
            target = *b;
        }
        if (!logical && !(a && a->Simd()) && b && b->Simd())
        {
            target = *b; // `s * v`: the Simd operand sets the type
        }
        // H7.7f (D909 overruled): beside a Simd operand, the other operand is a Simd of
        // the same type or a scalar of its lane type, so an untyped literal takes the lane
        // type (`v * 2.0` on f32x4 = f32 2.0; a shift count too).
        const auto k_OperandTarget = [&](const std::optional<Type>& h) -> std::optional<Type>
        {
            if (target.Simd() && !(h && h->Simd()))
            {
                if (h && !logical && !compare && !(*h == *target.m_Element))
                {
                    // Exactly the lane type: no implicit widening of the scalar either.
                    FailNonthrowing(m_S, "E0102",
                                    "operator '" + op + "' broadcasts a scalar of the lane type `" +
                                        DisplayType(*target.m_Element) + "` only (no implicit conversion); found `" +
                                        DisplayType(*h) + "`",
                                    e->m_Span);
                    return std::nullopt;
                }
                return *target.m_Element;
            }
            return shift ? std::optional<Type>{} : std::optional<Type>{target};
        };
        const auto k_FailOptionalCompare = [&](const Type& optType, const Type& otherType)
        {
            const bool k_MatchesPayload = optType.m_Element && otherType == *optType.m_Element;
            const std::string k_Hint = k_MatchesPayload
                                           ? "use '.contains(&value)' (from std::option), unwrap with 'if let', or "
                                             "compare against 'null'"
                                           : "unwrap with 'if let' or compare against 'null'";
            FailNonthrowing(m_S, "E0102",
                            "cannot compare optional '" + DisplayType(optType) + "' directly with '" +
                                DisplayType(otherType) + "'; " + k_Hint,
                            e->m_Span);
        };
        const Type* aEq = k_StripOuterHint(a);
        const Type* bEq = k_StripOuterHint(b);
        if (!logical && (op == "==" || op == "!=") && aEq && bEq &&
            ((aEq->m_Form == Type::Form::Optional) != (bEq->m_Form == Type::Form::Optional)))
        {
            const bool k_LeftIsOpt = aEq->m_Form == Type::Form::Optional;
            k_FailOptionalCompare(k_LeftIsOpt ? *aEq : *bEq, k_LeftIsOpt ? *bEq : *aEq);
            return;
        }
        const bool k_LeftOptUnhinted =
            !logical && (op == "==" || op == "!=") && aEq && aEq->m_Form == Type::Form::Optional && !bEq;
        const bool k_RightOptUnhinted =
            !logical && (op == "==" || op == "!=") && bEq && bEq->m_Form == Type::Form::Optional && !aEq;
        const auto k_IsCall = [](const E& x)
        {
            return x->m_Kind == Expr::Kind::Call || x->m_Kind == Expr::Kind::MethodCall;
        };
        // FR-889: avoid bypassing `target` when one side is an untyped number literal and
        // neither raw hint is an optional/slice (so `id(2) == 2.0` still gets `f64`).
        const bool k_UnhintedEqCalls = !logical && (op == "==" || op == "!=") && !a && !b &&
                                       (k_IsCall(e->m_Args[0]) || k_IsCall(e->m_Args[1])) &&
                                       (k_RawOptOrSlice || k_FirstNumber == k_SecondNumber);
        if (!checked[0])
        {
            // A shifted Simd keeps the Simd target (operand_target gives a shift operand
            // none); a shifted scalar still gets the lane type, so simd_binary names it.
            const bool k_ShiftedSimd = shift && a && a->Simd();
            const std::optional<Type> k_LhsTarget = (k_RightOptUnhinted || k_UnhintedEqCalls) ? std::nullopt
                                                    : target.Simd() && !k_ShiftedSimd ? k_OperandTarget(a)
                                                                                      : std::optional<Type>{target};
            if (Aborted())
            {
                return;
            }
            Expression(e->m_Args[0], k_LhsTarget);
            if (Aborted())
            {
                return;
            }
        }
        const bool k_LhsCheckedUnhinted = k_UnhintedEqCalls && !checked[0];
        if (k_LhsCheckedUnhinted)
        {
            const Type& lhsType = e->m_Args[0]->m_Type;
            if (lhsType.Numeric() || lhsType.Character() || lhsType.Pointer() ||
                (lhsType.m_Form == Type::Form::Named && lhsType.m_Name == "bool"))
            {
                a = lhsType;
                target = lhsType;
            }
        }
        if (!checked[1])
        {
            const std::optional<Type> k_RhsTarget =
                (k_LeftOptUnhinted || (k_UnhintedEqCalls && e->m_Args[0]->m_Type.m_Form == Type::Form::Optional))
                    ? std::nullopt
                : (k_UnhintedEqCalls && e->m_Args[0]->m_Type.Slice() &&
                   e->m_Args[0]->m_Type.m_Form == Type::Form::SharedReference)
                    ? std::optional<Type>{e->m_Args[0]->m_Type}
                    : k_OperandTarget(b);
            if (Aborted())
            {
                return;
            }
            Expression(e->m_Args[1], k_RhsTarget);
            if (Aborted())
            {
                return;
            }
        }
        if (e->m_Args[0]->m_Type.Pointer() || e->m_Args[1]->m_Type.Pointer())
        {
            // Pointer compare = address compare (icmp on ptr, unsigned order;
            // history.md#raw-memory Provenance lowering). Both sides must match one
            // pointer type.
            if (!compare)
            {
                PointerOperator(e->m_Span);
                return;
            }
            const Type k_PtrTarget = target.Pointer()                 ? target
                                     : e->m_Args[0]->m_Type.Pointer() ? e->m_Args[0]->m_Type
                                                                      : e->m_Args[1]->m_Type;
            if (!(e->m_Args[0]->m_Type == k_PtrTarget))
            {
                Coerce(e->m_Args[0], k_PtrTarget);
                if (Aborted())
                {
                    return;
                }
            }
            if (!(e->m_Args[1]->m_Type == k_PtrTarget))
            {
                Coerce(e->m_Args[1], k_PtrTarget);
                if (Aborted())
                {
                    return;
                }
            }
            e->m_Type = Type{"bool"};
            break;
        }
        if (e->m_Args[0]->m_Type.Simd() || e->m_Args[1]->m_Type.Simd())
        {
            SimdBinary(e, logical, compare, shift);
            break;
        }
        // `("a" + "b") + ("c" + "d")`: an operand only shows it is text once checked (a
        // parenthesised `+` chain folds to one literal), so the D601 fold runs here too.
        if (op == "+" && (e->m_Args[0]->m_Type.StringView() || e->m_Args[1]->m_Type.StringView()))
        {
            ConcatenateText(e);
            break;
        }
        // A generic call has no hint (`f.get<u64>(&p) != 7`: the result binds only when the
        // call is checked), so the fallback target typed the literal i32 and an optional
        // operand slipped through to lowering (E9000). Same rejection as the hinted path.
        const auto k_StripOuterForEq = [](const Type& t) -> const Type&
        {
            const Type* cur = &t;
            while (cur->Reference() && cur->m_Element && !(cur->Slice() && cur->m_Form == Type::Form::SharedReference))
            {
                cur = cur->m_Element.get();
            }
            return *cur;
        };
        const Type& lhsEqType = k_StripOuterForEq(e->m_Args[0]->m_Type);
        const Type& rhsEqType = k_StripOuterForEq(e->m_Args[1]->m_Type);
        const bool k_LeftOpt = lhsEqType.m_Form == Type::Form::Optional;
        const bool k_RightOpt = rhsEqType.m_Form == Type::Form::Optional;
        if (!logical && (op == "==" || op == "!=") && (k_LeftOpt != k_RightOpt))
        {
            k_FailOptionalCompare(k_LeftOpt ? lhsEqType : rhsEqType, k_LeftOpt ? rhsEqType : lhsEqType);
            return;
        }
        const bool k_SameOptEq = k_LeftOpt && k_RightOpt && lhsEqType == rhsEqType;
        const bool k_SameSliceEq = lhsEqType.Slice() && lhsEqType.m_Form == Type::Form::SharedReference &&
                                   rhsEqType.Slice() && rhsEqType.m_Form == Type::Form::SharedReference &&
                                   lhsEqType == rhsEqType;
        if (!logical && (op == "==" || op == "!=") && (k_SameOptEq || k_SameSliceEq) &&
            m_Program.LangInterface(LangItem::Eq) != nullptr)
        {
            e->m_Args[0]->m_Prechecked = true;
            e->m_Args[1]->m_Prechecked = true;
            if (OperatorCall(e, expected))
            {
                break;
            }
            if (Aborted())
            {
                return;
            }
        }
        if (!logical && target.Numeric() && (k_LeftOpt || k_RightOpt))
        {
            if (op == "==" || op == "!=")
            {
                k_FailOptionalCompare(k_LeftOpt ? e->m_Args[0]->m_Type : e->m_Args[1]->m_Type,
                                      k_LeftOpt ? e->m_Args[1]->m_Type : e->m_Args[0]->m_Type);
            }
            else
            {
                FailNonthrowing(m_S, "E0102", "operator requires numeric operands", e->m_Span);
            }
            return;
        }
        if (shift && !e->m_Args[1]->m_Type.Integer())
        {
            FailNonthrowing(m_S, "E0102", "shift count must be an integer", e->m_Args[1]->m_Span);
            return;
        }
        if (logical && target.m_Name != "bool")
        {
            FailNonthrowing(m_S, "E0102", "logical operators require bool", e->m_Span);
            return;
        }
        const bool k_Wrapping = op == "+%" || op == "-%" || op == "*%";
        // One E0102 per operator: a wrapping operator on a non-integer reports only the
        // wrapping message, not the generic numeric / integers ones as well.
        if (target.Character() && !logical)
        {
            if (!compare)
            {
                FailNonthrowing(m_S, "E0102", "char has no arithmetic; convert with 'as u32'", e->m_Span);
                return;
            }
        }
        else if (k_Wrapping && !target.Integer())
        {
            FailNonthrowing(m_S, "E0102", "wrapping operator requires integers", e->m_Span);
            return;
        }
        else if (!logical && !(compare && (op == "==" || op == "!=") && target.m_Name == "bool") && !target.Numeric())
        {
            const auto k_StripRefSlice = [](const Type& t) -> const Type&
            {
                const Type* cur = &t;
                while (cur->Reference() && cur->m_Element)
                {
                    cur = cur->m_Element.get();
                }
                return *cur;
            };
            const Type& lhs = k_StripRefSlice(e->m_Args[0]->m_Type);
            const Type& rhs = k_StripRefSlice(e->m_Args[1]->m_Type);
            if ((op == "==" || op == "!=") && lhs.m_Form == Type::Form::Array && lhs.m_Length == Type::k_Unsized &&
                rhs.m_Form == Type::Form::Array && rhs.m_Length == Type::k_Unsized)
            {
                FailNonthrowing(m_S, "E0102",
                                "slices cannot be compared with '" + op +
                                    "'; compare elements with 'a.eq(b)' (`Slice.eq`)",
                                e->m_Span);
                return;
            }
            if ((op == "==" || op == "!=") && (k_LeftOpt || k_RightOpt))
            {
                FailNonthrowing(m_S, "E0102",
                                "cannot compare optional '" + DisplayType(e->m_Args[0]->m_Type) + "' with '" +
                                    DisplayType(e->m_Args[1]->m_Type) +
                                    "'; import std::ops for optional equality, unwrap with 'if let', or compare "
                                    "against 'null'",
                                e->m_Span);
                return;
            }
            FailNonthrowing(m_S, "E0102", "operator requires numeric operands", e->m_Span);
            return;
        }
        else if (target.Floating() && !compare && op != "+" && op != "-" && op != "*" && op != "/")
        {
            FailNonthrowing(m_S, "E0102", "operator requires integers", e->m_Span);
            return;
        }
        const bool k_ScalarTarget =
            target.Numeric() || target.Character() || (target.m_Form == Type::Form::Named && target.m_Name == "bool");
        if (k_ScalarTarget)
        {
            if ((k_LhsCheckedUnhinted || checked[0]) && !(e->m_Args[0]->m_Type == target))
            {
                Coerce(e->m_Args[0], target);
                if (Aborted())
                {
                    return;
                }
            }
            if (checked[1] && !(e->m_Args[1]->m_Type == target))
            {
                Coerce(e->m_Args[1], target);
                if (Aborted())
                {
                    return;
                }
            }
        }
        e->m_Type = logical || compare ? Type{"bool"} : target;
        if (e->m_Args[0]->m_Constant && e->m_Args[1]->m_Constant)
        {
            // A char compare folds as its u32 scalars.
            e->m_Constant = Fold(op, *e->m_Args[0]->m_Constant, *e->m_Args[1]->m_Constant,
                                 target.Character() ? Type{"u32"} : target, e->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        if (const auto k_LeftVal = e->m_Args[0]->m_FloatingConstant, k_RightVal = e->m_Args[1]->m_FloatingConstant;
            k_LeftVal && k_RightVal)
        {
            const double k_Left = *k_LeftVal;
            const double k_Right = *k_RightVal;
            if (compare)
            {
                if (op == "==")
                {
                    e->m_Constant = k_Left == k_Right;
                }
                else if (op == "!=")
                {
                    e->m_Constant = k_Left != k_Right;
                }
                else if (op == "<")
                {
                    e->m_Constant = k_Left < k_Right;
                }
                else if (op == "<=")
                {
                    e->m_Constant = k_Left <= k_Right;
                }
                else if (op == ">")
                {
                    e->m_Constant = k_Left > k_Right;
                }
                else
                {
                    e->m_Constant = k_Left >= k_Right;
                }
            }
            else
            {
                const double k_Value = op == "+"   ? k_Left + k_Right
                                       : op == "-" ? k_Left - k_Right
                                       : op == "*" ? k_Left * k_Right
                                                   : k_Left / k_Right;
                e->m_FloatingConstant = RoundFloating(k_Value, target);
            }
        }
        break;
    }
    }
    if (Aborted())
    {
        return;
    }
    if (e->m_Type.m_Form == Type::Form::Array && e->m_Type.m_Length == Type::k_Unsized && !k_UnsizedAllowed)
    {
        FailNonthrowing(m_S, "E0102", "a slice's elements cannot be used as one value; index or borrow it", e->m_Span);
        return;
    }
    if (expected && !IsProjectedExpected(*expected))
    {
        m_AllowIndexWidening = k_IndexWidening;
        Coerce(e, *expected);
        m_AllowIndexWidening = false;
    }
}

// `base.field` once `base` is checked (the Member case; CI.3 a fn-pointer field callee).
void Checker::MemberOfCheckedBase(E& e)
{
    const Field* f = nullptr;
    size_t index = 0;
    for (size_t derefSteps = 0;; ++derefSteps)
    {
        Dereference(e->m_Args[0]);
        if (Aborted())
        {
            return;
        }
        std::tie(f, index) = ResolveField(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, false);
        if (Aborted())
        {
            return;
        }
        if (f)
        {
            break;
        }
        if (derefSteps >= k_MaxDerefSteps)
        {
            FailNonthrowing(m_S, "E0102",
                            "deref recursion limit (" + std::to_string(k_MaxDerefSteps) +
                                ") reached while looking up field '" + e->m_Text + "'",
                            e->m_Span);
            return;
        }
        const bool k_DerefOk = TryDerefStep(e->m_Args[0], e->m_Span);
        if (Aborted())
        {
            return;
        }
        const bool k_RawOk =
            k_DerefOk || TryRawPointerDerefStep(e->m_Args[0], e->m_Span, "field access '" + e->m_Text + "'");
        if (Aborted())
        {
            return;
        }
        if (!k_RawOk)
        {
            std::tie(f, index) = ResolveField(e->m_Args[0]->m_Type, e->m_Text, e->m_Span, true);
            if (Aborted() || !f)
            {
                return;
            }
            break;
        }
    }
    if (!f)
    {
        return;
    }
    // D2.6 (L-OWN.4b): materialize an rvalue base as a statement temporary so field access
    // produces a real subplace (e.g. `mk().s.view()` borrows `mk()` without copying `s` into
    // a second unconsumed temporary).
    if (!e->m_Args[0]->m_IsPlace)
    {
        auto temporary = MakeExpr();
        temporary->m_Kind = Expr::Kind::Temporary;
        temporary->m_Span = e->m_Args[0]->m_Span;
        temporary->m_Type = e->m_Args[0]->m_Type;
        temporary->m_Symbol = m_Symbols.FreshId(temporary->m_Span);
        if (Aborted() || temporary->m_Symbol < 0)
        {
            return;
        }
        temporary->m_IsPlace = true;
        temporary->m_Args.push_back(std::move(e->m_Args[0]));
        e->m_Args[0] = std::move(temporary);
    }
    if (!CUnionType(m_Program, e->m_Args[0]->m_Type))
    {
        e->m_BitWidth = Layout::BitWidth(*f); // H3.3a: a bitfield place
    }
    m_Links.IndexMember(*e, *f);
    if (const auto k_Found = m_Program.m_Structures->find(e->m_Args[0]->m_Type.m_Name);
        k_Found != m_Program.m_Structures->end() && !k_Found->second->m_Tuple)
    {
        Span at = (!e->m_Args.empty() && e->m_Args[0]->m_Span.m_End < e->m_Span.m_End)
                      ? MemberAfter(m_S.m_Text, e->m_Args[0]->m_Span.m_End)
                      : Span{};
        if (at.m_End <= at.m_Start)
        {
            at = e->m_Span;
        }
        WarnFieldDeprecated(m_Program, m_Unit, m_S, *k_Found->second, index, at);
    }
    // H3.1b3 (spec section 15 C unions): a member read / write / borrow is unsafe;
    // nothing tracks the active member.
    if (CUnionType(m_Program, e->m_Args[0]->m_Type))
    {
        if (m_UnsafeDepth == 0)
        {
            FailNonthrowing(m_S, "E0612",
                            "c union member '" + e->m_Text +
                                "' access requires an `unsafe { }` block (no active member is "
                                "tracked)",
                            e->m_Span);
            return;
        }
        e->m_UnionMember = true;
    }
    e->m_Type = f->m_Type;
    // H3.2a: a field of a packed record (or any place inside one) may sit below its
    // natural alignment.
    if (const auto* packed = PackedRecord(m_Program, e->m_Args[0]->m_Type); packed || e->m_Args[0]->m_PackedAlign != 0)
    {
        const uint64_t k_Natural = NaturalAlignment(f->m_Type);
        uint64_t align = k_Natural;
        if (packed)
        {
            align = Layout::FieldAlignment(k_Natural, *packed, *f, *m_Program.m_Target);
        }
        if (e->m_Args[0]->m_PackedAlign != 0)
        {
            align = std::min(align, e->m_Args[0]->m_PackedAlign);
        }
        e->m_PackedAlign = align < k_Natural ? align : 0;
    }
    e->m_FieldIndices.push_back(index);
    e->m_IsPlace = e->m_Args[0]->m_IsPlace;
    e->m_MutablePlace = e->m_Args[0]->m_MutablePlace;
    RawValueCheck(*e);
}
// Signature help (D234) re-analyzes the text with the call being typed closed, so the outer
// calls around it have too few arguments. In a probe analysis the arguments of a call with
// the wrong argument count are still checked (their errors dropped), so a nested call is
// indexed before the count error ends the declaration.
void Checker::ProbeArguments(E& e, bool instance)
{
    const DeprecatedSuppressGuard k_DepGuard(true);
    if (!m_Program.m_Resolutions || !m_Program.m_Resolutions->m_Probing || m_Program.m_Units.empty() ||
        m_Program.m_Units.front().get() != &m_Unit)
    {
        return;
    }
    for (size_t i = instance ? 1 : 0; i < e->m_Args.size(); ++i)
    {
        // A Stop mid-argument (a match arm's scope, a loop, a slice base) must not leak
        // into the next argument.
        const Unwind k_Restore(*this);
        (void)RecoverNonthrowing(m_S,
                                 [&]
                                 {
                                     Expression(e->m_Args[i]);
                                 });
        if (Aborted())
        {
            return;
        }
    }
}

} // namespace Agni
