#include "sema/passes/DistinctTypes.hpp"

#include <cstddef>
#include <set>
#include <string>

#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/passes/declaration_recovery.h"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckDistinctTypesAndEnums(Unit& unit, DeclarationRecovery& recovery,
                                const DistinctTypeRangeChecks& rangeChecks)
{
    // H3.1c slice 1: a distinct carries a Copy representation (handles, ids, scalars);
    // moves / drops through `from_repr` / `repr` land later (history.md#hardening-debt H3.1c).
    for (auto& structure : unit.module.structures)
    {
        if (!structure.distinct)
        {
            continue;
        }
        recovery.Check(
            *unit.source, structure,
            [&]() -> SemaBailKind
            {
                if (structure.c_enum)
                {
                    // R6a.7 slice 3 (spec 14): an integer representation, each constant
                    // in its range (E0501 from the literal check).
                    const auto& repr = structure.fields[0].type;
                    if (repr.form != Type::Named || !repr.integer() || repr.bits() > 64)
                    {
                        return FailNonThrowing(*unit.source, "E0609",
                                               "c enum '" + structure.name +
                                                   "' needs an integer representation of at "
                                                   "most 64 bits, not " +
                                                   display_type(repr),
                                               structure.fields[0].span);
                    }
                    std::set<std::string> names;
                    for (const auto& member : structure.c_enum_members)
                    {
                        if (!names.insert(member.name).second)
                        {
                            return FailNonThrowing(*unit.source, "E0101",
                                                   "duplicate c enum constant '" + member.name + "'", member.span);
                        }
                    }
                    if (rangeChecks.cEnumRanges)
                    {
                        rangeChecks.cEnumRanges(structure);
                    }
                }
                // HX1.5 (L1505): `D.from_repr` (and a c enum's `from_raw`) is built in; a
                // user method of that name would never be called (`repr` collides with
                // the representation field already, E0101).
                for (const auto& f : unit.module.functions)
                {
                    const auto dot = f.name.rfind('.');
                    if (dot == std::string::npos || f.name.substr(0, dot) != structure.name)
                    {
                        continue;
                    }
                    const auto method = f.name.substr(dot + 1);
                    if (method == "from_repr" || (structure.c_enum && method == "from_raw"))
                    {
                        return FailNonThrowing(*unit.source, "E0101",
                                               "'" + f.name + "' is the built-in conversion of " +
                                                   (structure.c_enum ? "c enum '" : "distinct type '") +
                                                   structure.name + "'; a method of that name would never be called",
                                               f.span);
                    }
                }
                if (structure.destructor)
                {
                    return FailNonThrowing(*unit.source, "E0901",
                                           "a destructor on distinct type '" + structure.name + "' is not implemented",
                                           structure.span);
                }
                if (!structure.fields[0].type.copyable())
                {
                    return FailNonThrowing(*unit.source, "E0901",
                                           "distinct type '" + structure.name + "' over " +
                                               display_type(structure.fields[0].type) +
                                               ": a non-Copy representation is not implemented",
                                           structure.fields[0].span);
                }
                return SemaBailKind::None;
            });
    }
    for (auto& enumeration : unit.module.enumerations)
    {
        if (enumeration.poisoned)
        {
            continue;
        }
        if (!enumeration.has_backing_int())
        {
            for (size_t i = 0; i < enumeration.variants.size(); ++i)
            {
                enumeration.variants[i].discriminant_value = Wide{i};
                enumeration.variants[i].has_discriminant = true;
            }
            continue;
        }
        recovery.Check(*unit.source, enumeration,
                       [&]() -> SemaBailKind
                       {
                           for (const auto& f : unit.module.functions)
                           {
                               const auto dot = f.name.rfind('.');
                               if (dot == std::string::npos || f.name.substr(0, dot) != enumeration.name)
                               {
                                   continue;
                               }
                               const auto method = f.name.substr(dot + 1);
                               if (method == "raw" || method == "from_raw")
                               {
                                   return FailNonThrowing(*unit.source, "E0101",
                                                          "'" + f.name + "' is the built-in conversion of " +
                                                              "integer-backed enum '" + enumeration.name +
                                                              "'; a method of that name would never be called",
                                                          f.span);
                               }
                           }
                           if (rangeChecks.backedEnumRanges)
                           {
                               rangeChecks.backedEnumRanges(enumeration);
                           }
                           return SemaBailKind::None;
                       });
    }
}

} // namespace Agni
