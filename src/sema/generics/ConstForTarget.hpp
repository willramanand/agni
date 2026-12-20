#pragma once

#include <string>

#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Build the caller path only on a failed field obligation.
template <typename Prefix>
void CheckConstForTarget(Program& program, const ProgramConstForReq& req, const Type& target, Source& source, Span span,
                         const Prefix& contextPrefix, const std::string& siteModuleOverride = {})
{
    if (req.is_enum)
    {
        const auto k_Found = program.enumerations->find(target.name);
        if (k_Found == program.enumerations->end())
        {
            return;
        }
        for (const auto& variant : k_Found->second->variants)
        {
            if (variant.inactive)
            {
                continue;
            }
            for (const auto& field : variant.fields)
            {
                const Type k_FieldType =
                    (!k_Found->second->generics.empty() && target.params && !target.params->empty())
                        ? substitute_type_params(program, k_Found->second->generics, *target.params, field.type)
                        : field.type;
                if (HasThreadBail())
                {
                    return;
                }
                const auto k_Reason = const_for_bound_miss(program, req.bound, k_FieldType);
                if (HasThreadBail())
                {
                    return;
                }
                if (!k_Reason.empty())
                {
                    std::string msg = contextPrefix();
                    msg += ": variant '";
                    msg += variant.name;
                    msg += "' field '";
                    msg += field.name;
                    msg += "' of ";
                    msg += display_type(target);
                    msg += " does not satisfy `const for` bound '";
                    msg += req.bound.name;
                    msg += "': ";
                    msg += k_Reason;
                    RecordThreadStop(source, "E0806", std::move(msg), span);
                    return;
                }
            }
        }
        return;
    }
    const auto k_Found = program.structures->find(target.name);
    if (k_Found == program.structures->end())
    {
        return;
    }
    const std::string& siteModule = siteModuleOverride.empty() ? req.site_module : siteModuleOverride;
    for (const auto& field : k_Found->second->fields)
    {
        if (!meta_field_visible(*k_Found->second, field, siteModule))
        {
            continue;
        }
        const Type k_FieldType =
            (!k_Found->second->generics.empty() && target.params && !target.params->empty())
                ? substitute_type_params(program, k_Found->second->generics, *target.params, field.type)
                : field.type;
        if (HasThreadBail())
        {
            return;
        }
        const auto k_Reason = const_for_bound_miss(program, req.bound, k_FieldType);
        if (HasThreadBail())
        {
            return;
        }
        if (!k_Reason.empty())
        {
            std::string msg = contextPrefix();
            msg += ": field '";
            msg += field.name;
            msg += "' of ";
            msg += display_type(target);
            msg += " does not satisfy `const for` bound '";
            msg += req.bound.name;
            msg += "': ";
            msg += k_Reason;
            RecordThreadStop(source, "E0806", std::move(msg), span);
            return;
        }
    }
}

} // namespace Agni
