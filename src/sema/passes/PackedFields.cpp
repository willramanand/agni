#include "sema/passes/PackedFields.hpp"

#include <string>

#include "ir/RecordLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckPackedFields(Unit& unit, DeclarationRecovery& recovery)
{
    for (auto& structure : unit.m_Module.m_Structures)
    {
        if (structure.m_CUnion || Layout::PackedCap(structure.m_Annotations) == 0)
        {
            continue;
        }
        recovery.Check(*unit.m_Source, structure,
                       [&]() -> SemaBailKind
                       {
                           if (structure.m_Destructor)
                           {
                               return FailNonThrowing(*unit.m_Source, "E0833",
                                                      "packed struct '" + structure.m_Name +
                                                          "' cannot have a destructor (packed fields are "
                                                          "cleanup-free)",
                                                      structure.m_Span);
                           }
                           for (const auto& field : structure.m_Fields)
                           {
                               if (field.m_Type.NeedsCleanup())
                               {
                                   return FailNonThrowing(*unit.m_Source, "E0833",
                                                          "packed field '" + field.m_Name + "' has type " +
                                                              DisplayType(field.m_Type) +
                                                              ", which needs cleanup (packed fields are cleanup-free); "
                                                              "keep owning values outside the packed record",
                                                          field.m_Span);
                               }
                           }
                           return SemaBailKind::None;
                       });
    }
}

} // namespace Agni
