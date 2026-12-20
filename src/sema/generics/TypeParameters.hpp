#pragma once

#include <vector>

#include "model/Function.hpp"
#include "sema/body/WorkerContext.hpp"

namespace Agni
{

struct Program;
struct GenericParam;

// R4c c3 (D115): while a generic fn's signature or body resolves, its type
// parameter names resolve to their opaque types (resolve_type_shape). Restores
// the outer scope on exit / Stop.
class TypeParameters
{
    const std::vector<GenericParam>*& m_Slot;
    const std::vector<GenericParam>* m_Outer;

public:
    TypeParameters(Program& owner, const Function& f) : m_Slot(ActiveTypeParameterSlot(owner)), m_Outer(m_Slot)
    {
        if (!f.m_Generics.empty())
        {
            m_Slot = &f.m_Generics;
        }
    }
    TypeParameters(Program& owner, const std::vector<GenericParam>& generics)
        : m_Slot(ActiveTypeParameterSlot(owner)), m_Outer(m_Slot)
    {
        m_Slot = &generics;
    }
    TypeParameters(const TypeParameters&) = delete;
    auto operator=(const TypeParameters&) -> TypeParameters& = delete;
    ~TypeParameters()
    {
        m_Slot = m_Outer;
    }
};

} // namespace Agni
