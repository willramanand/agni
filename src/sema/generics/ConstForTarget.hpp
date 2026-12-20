#pragma once

#include <string>

#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Build the caller path only on a failed field obligation.
template <typename Prefix>
void CheckConstForTarget(Program& program, const ProgramConstForReq& req, const Type& target, Source& source, Span span,
                         const Prefix& contextPrefix, const std::string& siteModuleOverride = {})
{
    if (req.m_IsEnum)
    {
        const auto k_Found = program.m_Enumerations->find(target.m_Name);
        if (k_Found == program.m_Enumerations->end())
        {
            return;
        }
        for (const auto& variant : k_Found->second->m_Variants)
        {
            if (variant.m_Inactive)
            {
                continue;
            }
            for (const auto& field : variant.m_Fields)
            {
                const Type k_FieldType =
                    (!k_Found->second->m_Generics.empty() && target.m_Params && !target.m_Params->empty())
                        ? substitute_type_params(program, k_Found->second->m_Generics, *target.m_Params, field.m_Type)
                        : field.m_Type;
                if (HasThreadBail())
                {
                    return;
                }
                const auto k_Reason = const_for_bound_miss(program, req.m_Bound, k_FieldType);
                if (HasThreadBail())
                {
                    return;
                }
                if (!k_Reason.empty())
                {
                    std::string msg = contextPrefix();
                    msg += ": variant '";
                    msg += variant.m_Name;
                    msg += "' field '";
                    msg += field.m_Name;
                    msg += "' of ";
                    msg += DisplayType(target);
                    msg += " does not satisfy `const for` bound '";
                    msg += req.m_Bound.m_Name;
                    msg += "': ";
                    msg += k_Reason;
                    RecordThreadStop(source, "E0806", std::move(msg), span);
                    return;
                }
            }
        }
        return;
    }
    const auto k_Found = program.m_Structures->find(target.m_Name);
    if (k_Found == program.m_Structures->end())
    {
        return;
    }
    const std::string& siteModule = siteModuleOverride.empty() ? req.m_SiteModule : siteModuleOverride;
    for (const auto& field : k_Found->second->m_Fields)
    {
        if (!meta_field_visible(*k_Found->second, field, siteModule))
        {
            continue;
        }
        const Type k_FieldType =
            (!k_Found->second->m_Generics.empty() && target.m_Params && !target.m_Params->empty())
                ? substitute_type_params(program, k_Found->second->m_Generics, *target.m_Params, field.m_Type)
                : field.m_Type;
        if (HasThreadBail())
        {
            return;
        }
        const auto k_Reason = const_for_bound_miss(program, req.m_Bound, k_FieldType);
        if (HasThreadBail())
        {
            return;
        }
        if (!k_Reason.empty())
        {
            std::string msg = contextPrefix();
            msg += ": field '";
            msg += field.m_Name;
            msg += "' of ";
            msg += DisplayType(target);
            msg += " does not satisfy `const for` bound '";
            msg += req.m_Bound.m_Name;
            msg += "': ";
            msg += k_Reason;
            RecordThreadStop(source, "E0806", std::move(msg), span);
            return;
        }
    }
}

} // namespace Agni
