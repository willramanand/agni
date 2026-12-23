#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/Reflection.hpp"
#include "sema/inference/NumericPolicy.hpp"
#include "source/Span.hpp"

namespace Agni
{

// True when `e` requires an expected type to resolve its own type (contextual call,
// leading-dot enum variant, unnamed initializer, or null).
[[nodiscard]]
inline auto IsContextualValueExpr(const Expr& e) noexcept -> bool
{
    if (e.m_ContextualCall)
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Borrow && e.m_Text == "&" && !e.m_Args.empty() && e.m_Args[0] &&
        IsContextualValueExpr(*e.m_Args[0]))
    {
        return true;
    }
    if ((e.m_Kind == Expr::Kind::Variant || e.m_Kind == Expr::Kind::Name) && e.m_Text.starts_with('.'))
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::Initializer && e.m_Text.empty())
    {
        return true;
    }
    return e.m_Kind == Expr::Kind::Null;
}

// RAII scope enabling read-only hint mode during Beta2026 peer scans (suppresses
// unsubstituted generic callee results in TypeHints.cpp).
struct PeerHintScope
{
    bool& m_Flag;
    bool m_Outer;
    explicit PeerHintScope(bool& flag) noexcept : m_Flag(flag), m_Outer(flag)
    {
        m_Flag = true;
    }
    ~PeerHintScope() noexcept
    {
        m_Flag = m_Outer;
    }
};

// True when `e` should be deferred behind concrete typed peers during order-independent
// Beta2026 inference (untyped numeric literals, contextual expressions, non-concrete arrays).
[[nodiscard]]
inline auto IsDeferrableInferenceExpr(const Expr& e) -> bool
{
    if (LiteralCategory(e).has_value())
    {
        return true;
    }
    if (IsContextualValueExpr(e))
    {
        return true;
    }
    if (e.m_Kind == Expr::Kind::ArrayLiteral)
    {
        if (e.m_Args.empty())
        {
            return true;
        }
        for (const auto& item : e.m_Args)
        {
            if (item && !IsDeferrableInferenceExpr(*item))
            {
                return false;
            }
        }
        return true;
    }
    if (e.m_Kind == Expr::Kind::ArrayRepeat)
    {
        return e.m_Args.empty() || !e.m_Args[0] || IsDeferrableInferenceExpr(*e.m_Args[0]);
    }
    return false;
}

// True when a synthesized parameter default references a declaring-module composite constant
// that must be expanded via `CompositeUse` at the call site rather than marked `m_Prechecked`.
[[nodiscard]]
inline auto IsDeferredConstDefaultRef(const Expr& e) noexcept -> bool
{
    return e.m_Kind == Expr::Kind::Name && e.m_Symbol < 0 && e.m_LinkName.Str().starts_with("agni_const_");
}

// True when a checked constant default expression already carries a finalized declaring-module
// value/type so it must never re-resolve identifiers in the caller's scope (V03, V10).
[[nodiscard]]
inline auto HasCheckedDefaultValue(const Expr& def, const Type& paramType) -> bool
{
    if (def.m_Type.m_Name.Empty())
    {
        return false;
    }
    if (IsDeferredConstDefaultRef(def))
    {
        return false;
    }
    if (def.m_Constant || def.m_FloatingConstant)
    {
        return true;
    }
    if (def.m_Kind == Expr::Kind::Integer &&
        (def.m_Literal == Expr::Literal::Text || def.m_Literal == Expr::Literal::Bytes ||
         def.m_Literal == Expr::Literal::CText || def.m_Literal == Expr::Literal::WText))
    {
        return true;
    }
    if (def.m_Kind == Expr::Kind::Name && (def.m_Symbol >= 0 || !def.m_LinkName.Empty()))
    {
        return true;
    }
    if (def.m_Kind == Expr::Kind::Variant && def.m_Type == paramType)
    {
        return true;
    }
    if (def.m_Kind == Expr::Kind::Null && def.m_Type == paramType)
    {
        return true;
    }
    if (def.m_Kind == Expr::Kind::Present)
    {
        return def.m_Type == paramType && def.m_Args.size() == 1 && def.m_Args[0] &&
               HasCheckedDefaultValue(*def.m_Args[0], def.m_Args[0]->m_Type);
    }
    if ((def.m_Kind == Expr::Kind::Initializer || def.m_Kind == Expr::Kind::ArrayLiteral ||
         def.m_Kind == Expr::Kind::ArrayRepeat) &&
        def.m_Type == paramType)
    {
        for (const auto& arg : def.m_Args)
        {
            if (arg && !HasCheckedDefaultValue(*arg, arg->m_Type))
            {
                return false;
            }
        }
        if (def.m_UpdateBase && !HasCheckedDefaultValue(*def.m_UpdateBase, def.m_UpdateBase->m_Type))
        {
            return false;
        }
        return true;
    }
    return false;
}

inline void MarkPrecheckedTree(Expr& e)
{
    e.m_Prechecked = true;
    for (auto& arg : e.m_Args)
    {
        if (arg)
        {
            MarkPrecheckedTree(*arg);
        }
    }
    if (e.m_UpdateBase)
    {
        MarkPrecheckedTree(*e.m_UpdateBase);
    }
}

// Clones a parameter's default expression with call-site provenance while preserving its
// declaring-module constant binding (never re-resolving identifiers in caller scope).
[[nodiscard]]
inline auto ExpandSynthesizedDefaultExpr(const Expr& def, const Type& paramType, Span callSpan) -> E
{
    E cloned = CloneConstantExpr(def, callSpan);
    if (HasCheckedDefaultValue(def, paramType))
    {
        if (cloned->m_Kind == Expr::Kind::Name && def.m_Symbol >= 0)
        {
            cloned->m_Symbol = def.m_Symbol;
        }
        cloned->m_IsPlace = false;
        cloned->m_MutablePlace = false;
        MarkPrecheckedTree(*cloned);
    }
    return cloned;
}

struct CallArityFailure
{
    std::string m_Message;
    Span m_Span{};
};

// Validates written argument count against a direct callee's `[required..total]` range.
// Returns true if valid; populates `outError` with §8.3 diagnostic details otherwise.
[[nodiscard]]
inline auto ValidateDirectCallArity(const Function& f, const std::string& calleeDisplay, const std::vector<E>& args,
                                    bool instance, Span callSpan, CallArityFailure& outError) -> bool
{
    const size_t k_Total = f.m_Parameters.size();
    const size_t k_Required = RequiredParameterCount(f);
    const size_t k_Written = args.size();
    if (k_Written >= k_Required && k_Written <= k_Total)
    {
        return true;
    }
    const size_t k_Offset = instance ? 1 : 0;
    const size_t k_DispReq = k_Required > k_Offset ? k_Required - k_Offset : 0;
    const size_t k_DispTotal = k_Total > k_Offset ? k_Total - k_Offset : 0;
    const size_t k_DispWritten = k_Written > k_Offset ? k_Written - k_Offset : 0;
    std::string msg = "wrong argument count for '" + calleeDisplay + "': expected ";
    if (k_DispReq < k_DispTotal)
    {
        msg += std::to_string(k_DispReq) + ".." + std::to_string(k_DispTotal) + " arguments";
    }
    else
    {
        msg += std::to_string(k_DispTotal) + " argument" + (k_DispTotal == 1 ? "" : "s");
    }
    msg += ", got " + std::to_string(k_DispWritten);
    Span errSpan = callSpan;
    if (k_Written < k_Required)
    {
        msg += "; missing required parameter '" + f.m_Parameters[k_Written].m_Name + "'";
    }
    else if (k_Written > k_Total)
    {
        msg += "; unexpected excess argument";
        if (k_Total < args.size() && args[k_Total])
        {
            errSpan = args[k_Total]->m_Span;
        }
    }
    outError = CallArityFailure{std::move(msg), errSpan};
    return false;
}

// Appends synthesized default arguments for omitted trailing slots `written..total-1`.
// Returns the number of defaults expanded. Call ONLY after generic inference settles (V09).
inline auto ExpandTrailingCallDefaults(Expr& call, const Function& f, size_t written) -> size_t
{
    const size_t k_Total = f.m_Parameters.size();
    if (written >= k_Total)
    {
        return 0;
    }
    size_t added = 0;
    for (size_t i = written; i < k_Total; ++i)
    {
        const Parameter& param = f.m_Parameters[i];
        if (!param.m_HasDefault || !param.m_DefaultExpr)
        {
            break;
        }
        call.m_Args.push_back(ExpandSynthesizedDefaultExpr(*param.m_DefaultExpr, param.m_Type, call.m_Span));
        ++added;
    }
    call.m_SynthesizedDefaults = static_cast<uint8_t>(added > 255 ? 255 : added);
    return added;
}

// Single shared Beta2026 helper: validates direct-call arity, checks for rejected `_` value
// arguments, and (when `expandDefaultsNow` is true) appends omitted trailing default arguments.
template <typename FailFn, typename InvalidateFn>
inline auto BindAndExpandCallDefaults(Expr& call, const Function& f, const std::string& calleeDisplay, bool instance,
                                      bool hasDefaults, bool expandDefaultsNow, FailFn&& fail,
                                      InvalidateFn&& invalidate) -> bool
{
    const size_t k_Start = instance ? 1 : 0;
    for (size_t i = k_Start; i < call.m_Args.size(); ++i)
    {
        const auto& arg = call.m_Args[i];
        if (arg && arg->m_Kind == Expr::Kind::Name && arg->m_Text == "_")
        {
            fail("'_' cannot be used as a value argument; omit only trailing defaulted parameters", arg->m_Span);
            return false;
        }
    }
    if (hasDefaults)
    {
        CallArityFailure err;
        if (!ValidateDirectCallArity(f, calleeDisplay, call.m_Args, instance, call.m_Span, err))
        {
            fail(err.m_Message, err.m_Span);
            return false;
        }
        if (expandDefaultsNow)
        {
            const size_t k_Written = call.m_Args.size();
            ExpandTrailingCallDefaults(call, f, k_Written);
            for (size_t i = k_Written; i < call.m_Args.size(); ++i)
            {
                invalidate(*call.m_Args[i]);
            }
        }
    }
    return true;
}

} // namespace Agni
