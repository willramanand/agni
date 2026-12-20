#include "sema/body/Materialize.hpp"

#include <cstddef>

#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "sema/types/Construction.hpp"

namespace Agni
{

InstanceMaterializer::InstanceMaterializer(Program& program)
    : m_Program(program), m_DiagnosticMarks(program.m_Units.size(), 0), m_WarningMarks(program.m_Units.size(), 0)
{
}

auto InstanceMaterializer::Try(Unit& unit, const DeferredInstanceRequest& request) -> bool
{
    for (size_t k = 0; k < m_Program.m_Units.size(); ++k)
    {
        const auto* src = m_Program.m_Units[k] ? m_Program.m_Units[k]->m_Source : nullptr;
        m_DiagnosticMarks[k] = src ? src->m_Diagnostics.size() : 0;
        m_WarningMarks[k] = src ? src->m_Warnings.size() : 0;
    }
    const size_t k_RetainedNameBytes = m_Program.m_InstanceNameBytes;
    const size_t k_SInst0 = m_Program.m_StructureInstances.size();
    const size_t k_EInst0 = m_Program.m_EnumerationInstances.size();
    const size_t k_Tup0 = m_Program.m_TupleStructures.size();
    const size_t k_Rshape0 = m_Program.m_ResultShapes.size();
    const size_t k_Unsettled0 = m_Program.m_UnsettledInstances.size();
    const size_t k_Ibc0 = m_Program.m_InstanceBoundChecks.size();
    const size_t k_Abc0 = m_Program.m_AliasBoundChecks.size();
    const ThreadBailKind k_SavedBail = CurrentThreadBail();
    ClearThreadBail();
    bool matFailed = false;
    switch (request.m_Kind)
    {
    case DeferredInstanceRequest::Kind::Tuple:
        (void)MakeTuple(m_Program, &unit, request.m_Args, request.m_UseSpan);
        break;
    case DeferredInstanceRequest::Kind::ResultShape:
        if (request.m_Args.size() == 2)
        {
            (void)ResolveResultShape(m_Program, unit, Type::Result(request.m_Args[0], request.m_Args[1]),
                                     request.m_UseSpan);
        }
        break;
    case DeferredInstanceRequest::Kind::StructureInstance:
    {
        const auto k_It = m_Program.m_Structures->find(request.m_TemplateName);
        if (k_It != m_Program.m_Structures->end())
        {
            (void)InstantiateType(m_Program, k_It->second, nullptr, request.m_Args, &unit, request.m_UseSpan);
        }
        break;
    }
    case DeferredInstanceRequest::Kind::EnumerationInstance:
    {
        const auto k_It = m_Program.m_Enumerations->find(request.m_TemplateName);
        if (k_It != m_Program.m_Enumerations->end())
        {
            (void)InstantiateType(m_Program, nullptr, k_It->second, request.m_Args, &unit, request.m_UseSpan);
        }
        break;
    }
    }
    if (HasThreadBail())
    {
        matFailed = true;
    }
    if (CurrentThreadBail() != ThreadBailKind::Cancelled)
    {
        SetThreadBail(k_SavedBail);
    }
    bool emitted = false;
    for (size_t k = 0; k < m_Program.m_Units.size(); ++k)
    {
        const auto* src = m_Program.m_Units[k] ? m_Program.m_Units[k]->m_Source : nullptr;
        if (src && (src->m_Diagnostics.size() > m_DiagnosticMarks[k] || src->m_Warnings.size() > m_WarningMarks[k]))
        {
            emitted = true;
            break;
        }
    }
    if (matFailed || emitted)
    {
        for (size_t k = 0; k < m_Program.m_Units.size(); ++k)
        {
            if (auto* src = m_Program.m_Units[k] ? m_Program.m_Units[k]->m_Source : nullptr)
            {
                src->m_Diagnostics.resize(m_DiagnosticMarks[k]);
                src->m_Warnings.resize(m_WarningMarks[k]);
            }
        }
        if (m_Program.m_Structures)
        {
            for (size_t i = k_SInst0; i < m_Program.m_StructureInstances.size(); ++i)
            {
                m_Program.m_Structures->erase(m_Program.m_StructureInstances[i]->m_Type.m_Name.Str());
            }
            for (size_t i = k_Tup0; i < m_Program.m_TupleStructures.size(); ++i)
            {
                m_Program.m_Structures->erase(m_Program.m_TupleStructures[i]->m_Type.m_Name.Str());
            }
        }
        if (m_Program.m_Enumerations)
        {
            for (size_t i = k_EInst0; i < m_Program.m_EnumerationInstances.size(); ++i)
            {
                m_Program.m_Enumerations->erase(m_Program.m_EnumerationInstances[i]->m_Type.m_Name.Str());
            }
            for (size_t i = k_Rshape0; i < m_Program.m_ResultShapes.size(); ++i)
            {
                m_Program.m_Enumerations->erase(m_Program.m_ResultShapes[i]->m_Type.m_Name.Str());
            }
        }
        // Discarded instances have no retained name. Serial checking will
        // charge any names it creates, just as it does without worker waves.
        m_Program.m_InstanceNameBytes = k_RetainedNameBytes;
        m_Program.m_StructureInstances.resize(k_SInst0);
        m_Program.m_EnumerationInstances.resize(k_EInst0);
        m_Program.m_TupleStructures.resize(k_Tup0);
        m_Program.m_ResultShapes.resize(k_Rshape0);
        m_Program.m_UnsettledInstances.resize(k_Unsettled0);
        m_Program.m_InstanceBoundChecks.resize(k_Ibc0);
        m_Program.m_AliasBoundChecks.resize(k_Abc0);
        return false;
    }
    return true;
}

} // namespace Agni
