#include "sema/generics/CallableBounds.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/types/Construction.hpp"

namespace Agni
{

auto ClosureFnConformance(Program& program, const Type& argument) -> std::optional<FnConformance>
{
    if (argument.FnPointer())
    {
        if (argument.CFnPointer())
        {
            return std::nullopt;
        }
        return FnConformance{argument};
    }
    if (const auto k_Found = program.m_Structures->find(argument.m_Name.Str());
        argument.m_Form == Type::Form::Named && k_Found != program.m_Structures->end() && k_Found->second->m_Closure)
    {
        const Function& closure = *k_Found->second->m_Closure;
        std::vector<Type> params;
        for (size_t i = 1; i < closure.m_Parameters.size(); ++i)
        {
            params.push_back(closure.m_Parameters[i].m_Type);
        }
        Type returned = closure.m_Result;
        if (closure.m_AsyncFunction)
        {
            if (closure.m_Generics.empty() && closure.m_AsyncOp)
            {
                returned = closure.m_AsyncOp->m_Type;
            }
            else if (!closure.m_Generics.empty() && closure.m_AsyncOp && k_Found->second->m_InstanceOf)
            {
                returned = InstantiateType(program, closure.m_AsyncOp, nullptr, k_Found->second->m_InstanceArgs);
                if (HasThreadBail())
                {
                    return std::nullopt;
                }
            }
        }
        return FnConformance{Type::FunctionPointer(std::move(params), std::move(returned), false),
                             k_Found->second->m_ClosureMutable, k_Found->second->m_ClosureOnce, &closure};
    }
    return std::nullopt;
}
auto SatisfiesFnBound(Program& program, const GenericParam& p, const Type& sig, const Type& argument,
                      const GenericParam* own) -> bool
{
    const auto k_Same = [&](const std::vector<Type>& params, const Type& result)
    {
        if (params.size() != sig.m_Params->size() || result != *sig.m_Element)
        {
            return false;
        }
        for (size_t i = 0; i < params.size(); ++i)
        {
            if (params[i] != (*sig.m_Params)[i])
            {
                return false;
            }
        }
        return true;
    };
    const auto k_KindMeets = [&](bool mutableClosure, bool onceClosure)
    {
        return p.m_FnBoundOnce || (!onceClosure && (p.m_FnBoundMutable || !mutableClosure));
    };
    const auto k_ClosureLendsEnv = [&](const Function& lit)
    {
        if (lit.m_Parameters.empty() || lit.m_Parameters[0].m_Name != "$env" ||
            !lit.m_Parameters[0].m_Type.ContainsBorrow())
        {
            return false;
        }
        if (lit.m_AsyncFunction && !lit.m_ClosureCaptures.empty())
        {
            return true;
        }
        if (lit.m_BorrowSource == 0)
        {
            return true;
        }
        return lit.m_BorrowSourcesMore &&
               std::ranges::find(*lit.m_BorrowSourcesMore, size_t{0}) != lit.m_BorrowSourcesMore->end();
    };
    const auto k_Conforms = ClosureFnConformance(program, argument);
    if (HasThreadBail())
    {
        return false;
    }
    if (k_Conforms)
    {
        if (!p.m_FnBoundLending && k_Conforms->m_Literal && k_ClosureLendsEnv(*k_Conforms->m_Literal))
        {
            return false;
        }
        return k_KindMeets(k_Conforms->m_MutableBody, k_Conforms->m_OnceBody) &&
               k_Same(*k_Conforms->m_Signature.m_Params, *k_Conforms->m_Signature.m_Element);
    }
    if (argument.InterfaceReference() && argument.m_Element->FnInterface())
    {
        if (p.m_FnBoundLending)
        {
            return false;
        }
        const auto& fn = *argument.m_Element;
        // A shared FnMut view cannot be called directly. Moving the view into an
        // FnMut or FnOnce parameter cannot grant exclusive access to its captures.
        const bool k_Exclusive = argument.m_Form == Type::Form::MutableReference;
        if (fn.FnInterfaceMutable() && !k_Exclusive)
        {
            return false;
        }
        return k_KindMeets(k_Exclusive, false) && k_Same(*fn.m_Params, *fn.m_Element);
    }
    if (argument.m_Form == Type::Form::Parameter)
    {
        const GenericParam* resolved = own ? own : ScopeTypeParameter(program, argument);
        if (resolved && !resolved->m_FnSignature)
        {
            resolved = nullptr;
        }
        if (resolved && resolved->m_FnBoundLending && !p.m_FnBoundLending)
        {
            return false;
        }
        return resolved && k_KindMeets(resolved->m_FnBoundMutable, resolved->m_FnBoundOnce) &&
               k_Same(*resolved->m_FnSignature->m_Params, *resolved->m_FnSignature->m_Element);
    }
    return false;
}

} // namespace Agni
