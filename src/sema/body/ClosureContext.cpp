#include "sema/body/ClosureContext.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>

#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/Type.hpp"
#include "sema/generics/Parameters.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto ClosureNeedsInference(const Function& f) -> bool
{
    if (!f.m_Closure)
    {
        return false;
    }
    if (f.m_InferClosureResult || (f.m_Result.m_Form == Type::Form::Named && f.m_Result.m_Name.Empty()))
    {
        return true;
    }
    return std::ranges::any_of(f.m_Parameters,
                               [](const Parameter& p)
                               {
                                   return p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty();
                               });
}
auto ClosureContextOf(const Type* expected, const Type* callbackResult) -> ClosureContext
{
    ClosureContext ctx;
    if (expected)
    {
        const Type* sig = nullptr;
        if (expected->FnPointer() || expected->FnInterface())
        {
            sig = expected;
        }
        else if ((expected->Reference() || expected->m_Form == Type::Form::Owner) && expected->m_Element &&
                 expected->m_Element->FnInterface())
        {
            sig = expected->m_Element.get();
        }
        if (sig && sig->m_Params)
        {
            ctx.m_Params = *sig->m_Params;
            if (sig->m_Element && (sig->m_Element->m_Form != Type::Form::Named || !sig->m_Element->m_Name.Empty()))
            {
                ctx.m_Result = *sig->m_Element;
            }
        }
    }
    if (callbackResult)
    {
        if (callbackResult->SignatureLeaf() && callbackResult->m_Params)
        {
            if (!ctx.m_Params)
            {
                ctx.m_Params = *callbackResult->m_Params;
            }
            if (!ctx.m_Result && callbackResult->m_Element &&
                (callbackResult->m_Element->m_Form != Type::Form::Named || !callbackResult->m_Element->m_Name.Empty()))
            {
                ctx.m_Result = *callbackResult->m_Element;
            }
        }
        else if (!ctx.m_Result && (callbackResult->m_Form != Type::Form::Named || !callbackResult->m_Name.Empty()))
        {
            ctx.m_Result = *callbackResult;
        }
    }
    return ctx;
}
auto FillClosureContext(Source& s, const Function* currentFunction, Function& f, const ClosureContext& ctx,
                        Span literalSpan) -> bool
{
    const size_t k_UserCount = f.m_Parameters.size();
    bool filled = false;
    const bool k_AnyOmitted =
        std::ranges::any_of(f.m_Parameters,
                            [](const Parameter& p)
                            {
                                return p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty();
                            });
    if (ctx.m_Params && k_AnyOmitted)
    {
        if (ctx.m_Params->size() != k_UserCount)
        {
            RecordThreadStop(s, "E0102",
                             "closure takes " + std::to_string(k_UserCount) + " parameter" +
                                 (k_UserCount == 1 ? "" : "s") + ", expected " + std::to_string(ctx.m_Params->size()),
                             literalSpan);
            return false;
        }
        for (size_t i = 0; i < k_UserCount; ++i)
        {
            auto& p = f.m_Parameters[i];
            if (p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty())
            {
                const Type& fill = (*ctx.m_Params)[i];
                if (fill.m_Form == Type::Form::Named && fill.m_Name.Empty())
                {
                    continue;
                }
                if (fill.m_Name == "void")
                {
                    RecordThreadStop(s, "E0102", "parameters cannot have type void", p.m_Span);
                    return false;
                }
                p.m_Type = fill;
                filled = true;
                if (currentFunction && f.m_Generics.empty() && NeedsSubstitution(p.m_Type))
                {
                    f.m_Generics = currentFunction->m_Generics;
                }
            }
        }
    }
    for (const auto& p : f.m_Parameters)
    {
        if (p.m_Type.m_Form == Type::Form::Named && p.m_Type.m_Name.Empty())
        {
            RecordThreadStop(s, "E0102",
                             "closure parameter '" + p.m_Name +
                                 "' requires a type annotation (no immediate "
                                 "expected callable type)",
                             p.m_Span);
            return false;
        }
    }
    return filled;
}

} // namespace Agni
