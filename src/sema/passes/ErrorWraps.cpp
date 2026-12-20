#include "sema/passes/ErrorWraps.hpp"

#include <cstddef>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto CheckWrapTarget(Source& source, const Field& cause) -> SemaBailKind
{
    if ((cause.m_Type.m_Form != Type::Form::Named && cause.m_Type.m_Form != Type::Form::Parameter) ||
        cause.m_Type.IsTupleType())
    {
        return FailNonThrowing(source, "E0305",
                               "`wraps` needs a nominal error type; " + DisplayType(cause.m_Type) +
                                   " (tuple, optional, reference, owner, pointer, array or Result) "
                                   "cannot be wrapped",
                               cause.m_Span);
    }
    return SemaBailKind::None;
}
auto CheckWraps(Source& source, const Enumeration& enumeration) -> SemaBailKind
{
    std::vector<const Variant*> wraps;
    for (const auto& variant : enumeration.m_Variants)
    {
        if (variant.m_Wraps)
        {
            wraps.push_back(&variant);
        }
    }
    for (size_t i = 0; i < wraps.size(); ++i)
    {
        const auto& target = wraps[i]->m_Fields[0].m_Type;
        const auto& span = wraps[i]->m_Fields[0].m_Span;
        if (target.m_Form == Type::Form::Parameter && wraps.size() > 1)
        {
            return FailNonThrowing(source, "E0304",
                                   "a variant wrapping type parameter " + target.m_Name +
                                       " must be the enum's only `wraps` variant (an instance "
                                       "could wrap one type twice)",
                                   span);
        }
        for (size_t j = 0; j < i; ++j)
        {
            if (wraps[j]->m_Fields[0].m_Type == target)
            {
                return FailNonThrowing(source, "E0304",
                                       "variants '" + wraps[j]->m_Name + "' and '" + wraps[i]->m_Name + "' both wrap " +
                                           DisplayType(target),
                                       span);
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
