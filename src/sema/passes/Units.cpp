#include "sema/passes/Units.hpp"

#include <cstddef>
#include <vector>

#include "model/Arena.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"

namespace Agni
{

PhaseUnits::PhaseUnits(const Program& program, CheckScope scope) : m_Program(program), m_Scope(scope)
{
    if (RootOnly())
    {
        m_Declarations.push_back(0);
        return;
    }
    m_Declarations.reserve(program.m_Units.size());
    for (size_t i = 0; i < program.m_Units.size(); ++i)
    {
        if (program.m_Units[i]->m_SnapshotHydrated)
        {
            m_HasHydrated = true;
        }
        else
        {
            m_Declarations.push_back(i);
        }
    }
    if (m_HasHydrated)
    {
        m_Filtered.reserve(program.m_Order.size());
        for (const size_t k_Index : program.m_Order)
        {
            if (!program.m_Units[k_Index]->m_SnapshotHydrated)
            {
                m_Filtered.push_back(k_Index);
            }
        }
    }
}

auto PhaseUnits::DependencyOrder() const -> const std::vector<size_t>&
{
    if (RootOnly())
    {
        return m_Declarations;
    }
    return m_HasHydrated ? m_Filtered : m_Program.m_Order;
}

ScopedUnitVisit::ScopedUnitVisit(Program& program, Unit* unit)
    : ScopedUnitVisit(program, unit, unit ? EnsureArena(unit->m_Module).get() : nullptr)
{
}

ScopedUnitVisit::ScopedUnitVisit(Program& program, const Unit* unit, AstArena* arena)
    : m_Program(program), m_Outer(program.m_CheckingUnit), m_ArenaScope(arena)
{
    m_Program.m_CheckingUnit = unit;
}

ScopedUnitVisit::~ScopedUnitVisit()
{
    m_Program.m_CheckingUnit = m_Outer;
}

} // namespace Agni
