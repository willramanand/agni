#include "sema/passes/PackedFields.hpp"

#include <string>

#include "ir/record_layout.h"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckPackedFields(Unit& unit, DeclarationRecovery& recovery)
{
    for (auto& structure : unit.module.structures)
    {
        if (structure.c_union || layout::PackedCap(structure.annotations) == 0)
        {
            continue;
        }
        recovery.Check(*unit.source, structure,
                       [&]() -> SemaBailKind
                       {
                           if (structure.destructor)
                           {
                               return FailNonThrowing(*unit.source, "E0833",
                                                      "packed struct '" + structure.name +
                                                          "' cannot have a destructor (packed fields are "
                                                          "cleanup-free)",
                                                      structure.span);
                           }
                           for (const auto& field : structure.fields)
                           {
                               if (field.type.needs_cleanup())
                               {
                                   return FailNonThrowing(
                                       *unit.source, "E0833",
                                       "packed field '" + field.name + "' has type " + display_type(field.type) +
                                           ", which needs cleanup (packed fields are cleanup-free); "
                                           "keep owning values outside the packed record",
                                       field.span);
                               }
                           }
                           return SemaBailKind::None;
                       });
    }
}

} // namespace Agni
