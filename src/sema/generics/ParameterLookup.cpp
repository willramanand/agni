#include "sema/generics/ParameterLookup.hpp"

#include "model/GenericParam.hpp"
#include "model/Type.hpp"
#include "sema/body/WorkerContext.hpp"

namespace Agni
{

// The scope's type parameter `t` names (the innermost, last, non-const one),
// else null; CheckInstanceBounds and MarkerRule read the same one.
auto ScopeTypeParameter(const Program& program, const Type& t) -> const GenericParam*
{
    const auto k_Matches = [&](const GenericParam& p)
    {
        return p.m_Name == t.m_Name && (t.m_ParameterScope.Empty() || p.m_Type.m_ParameterScope == t.m_ParameterScope);
    };
    const GenericParam* found = nullptr;
    if (const auto* params = ActiveTypeParameters(program))
    {
        for (const auto& p : *params)
        {
            if (k_Matches(p) && !p.m_ConstType)
            {
                found = &p;
            }
            for (const auto& q : p.m_Projections)
            {
                if (k_Matches(q))
                {
                    found = &q; // R4-2: a bounded projection `T.Name`
                }
            }
        }
    }
    return found;
}

} // namespace Agni
