#include "analysis/ModuleAdmission.hpp"

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Module.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// Check the written declaration even when the caller has already prefixed a
// package ID. Shipped imports are resolved under std_root(). Entry files use
// shipped_std_entry().
auto RefuseStdOnly(const Unit& unit) -> bool
{
    if (!unit.m_ShippedStd && unit.m_Module.m_DeclaredStdRoot.m_End != 0)
    {
        RecordFailure(*unit.m_Source, Diagnostic{"E0116",
                                                 "only the shipped standard library can declare modules under the "
                                                 "reserved root 'std'; rename the first module component",
                                                 unit.m_Module.m_DeclaredStdRoot,
                                                 unit.m_Source->Locate(unit.m_Module.m_DeclaredStdRoot)});
        return false;
    }
    if (!unit.m_ShippedStd && !unit.m_Module.m_StdOnly.empty())
    {
        const Span k_Span = unit.m_Module.m_StdOnly.begin()->second;
        RecordFailure(*unit.m_Source, Diagnostic{"E0111", "pub(std) is reserved for the shipped std; use pub", k_Span,
                                                 unit.m_Source->Locate(k_Span)});
        return false;
    }
    return true;
}

} // namespace Agni
