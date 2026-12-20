#include "sema/body/LocalTypes.hpp"

#include <cstddef>
#include <string>

#include "model/Type.hpp"
#include "sema/body/BindingScopes.hpp"
#include "sema/types/Resolve.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Resolves a type written inside a body: array lengths must not name local
// bindings. The outermost scope holds the module's constants, which lengths may
// name. Function-local bindings (scopes above the module globals) never name
// constant lengths.
auto LocalBindingNames(const BindingScopes& scopes) -> LocalNames
{
    return [&scopes](const std::string& name)
    {
        for (size_t i = 1; i < scopes.Size(); ++i)
        {
            if (scopes[i].contains(name))
            {
                return true;
            }
        }
        return false;
    };
}
auto ResolveLocalType(Program& program, Unit& unit, const BindingScopes& scopes, const Type& type, Span span) -> Type
{
    const LocalNames k_Locals = LocalBindingNames(scopes);
    return ResolveType(program, unit, type, span, &k_Locals);
}

} // namespace Agni
