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
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

void CheckDistinctTypesAndEnums(Unit& unit, DeclarationRecovery& recovery, const DistinctTypeRangeChecks& rangeChecks)
{
    // H3.1c slice 1: a distinct carries a Copy representation (handles, ids, scalars);
    // moves / drops through `from_repr` / `repr` land later (history.md#hardening-debt H3.1c).
    for (auto& structure : unit.m_Module.m_Structures)
    {
        if (!structure.m_Distinct)
        {
            continue;
        }
        recovery.Check(
            *unit.m_Source, structure,
            [&]() -> SemaBailKind
            {
                if (structure.m_CEnum)
                {
                    // R6a.7 slice 3 (spec 14): an integer representation, each constant
                    // in its range (E0501 from the literal check).
                    const auto& repr = structure.m_Fields[0].m_Type;
                    if (repr.m_Form != Type::Form::Named || !repr.Integer() || repr.Bits() > 64)
                    {
                        return FailNonThrowing(*unit.m_Source, "E0609",
                                               "c enum '" + structure.m_Name +
                                                   "' needs an integer representation of at "
                                                   "most 64 bits, not " +
                                                   DisplayType(repr),
                                               structure.m_Fields[0].m_Span);
                    }
                    std::set<std::string> names;
                    for (const auto& member : structure.m_CEnumMembers)
                    {
                        if (!names.insert(member.m_Name).second)
                        {
                            return FailNonThrowing(*unit.m_Source, "E0101",
                                                   "duplicate c enum constant '" + member.m_Name + "'", member.m_Span);
                        }
                    }
                    if (rangeChecks.m_CEnumRanges)
                    {
                        rangeChecks.m_CEnumRanges(structure);
                    }
                }
                // HX1.5 (L1505): `D.from_repr` (and a c enum's `from_raw`) is built in; a
                // user method of that name would never be called (`repr` collides with
                // the representation field already, E0101).
                for (const auto& f : unit.m_Module.m_Functions)
                {
                    const auto k_Dot = f.m_Name.rfind('.');
                    if (k_Dot == std::string::npos || f.m_Name.substr(0, k_Dot) != structure.m_Name)
                    {
                        continue;
                    }
                    const auto k_Method = f.m_Name.substr(k_Dot + 1);
                    if (k_Method == "from_repr" || (structure.m_CEnum && k_Method == "from_raw"))
                    {
                        return FailNonThrowing(*unit.m_Source, "E0101",
                                               "'" + f.m_Name + "' is the built-in conversion of " +
                                                   (structure.m_CEnum ? "c enum '" : "distinct type '") +
                                                   structure.m_Name + "'; a method of that name would never be called",
                                               f.m_Span);
                    }
                }
                if (structure.m_Destructor)
                {
                    return FailNonThrowing(*unit.m_Source, "E0901",
                                           "a destructor on distinct type '" + structure.m_Name +
                                               "' is not implemented",
                                           structure.m_Span);
                }
                if (!structure.m_Fields[0].m_Type.Copyable())
                {
                    return FailNonThrowing(*unit.m_Source, "E0901",
                                           "distinct type '" + structure.m_Name + "' over " +
                                               DisplayType(structure.m_Fields[0].m_Type) +
                                               ": a non-Copy representation is not implemented",
                                           structure.m_Fields[0].m_Span);
                }
                return SemaBailKind::None;
            });
    }
    for (auto& enumeration : unit.m_Module.m_Enumerations)
    {
        if (enumeration.m_Poisoned)
        {
            continue;
        }
        if (!enumeration.HasBackingInt())
        {
            for (size_t i = 0; i < enumeration.m_Variants.size(); ++i)
            {
                enumeration.m_Variants[i].m_DiscriminantValue = Wide{i};
                enumeration.m_Variants[i].m_HasDiscriminant = true;
            }
            continue;
        }
        recovery.Check(*unit.m_Source, enumeration,
                       [&]() -> SemaBailKind
                       {
                           for (const auto& f : unit.m_Module.m_Functions)
                           {
                               const auto k_Dot = f.m_Name.rfind('.');
                               if (k_Dot == std::string::npos || f.m_Name.substr(0, k_Dot) != enumeration.m_Name)
                               {
                                   continue;
                               }
                               const auto k_Method = f.m_Name.substr(k_Dot + 1);
                               if (k_Method == "raw" || k_Method == "from_raw")
                               {
                                   return FailNonThrowing(*unit.m_Source, "E0101",
                                                          "'" + f.m_Name + "' is the built-in conversion of " +
                                                              "integer-backed enum '" + enumeration.m_Name +
                                                              "'; a method of that name would never be called",
                                                          f.m_Span);
                               }
                           }
                           if (rangeChecks.m_BackedEnumRanges)
                           {
                               rangeChecks.m_BackedEnumRanges(enumeration);
                           }
                           return SemaBailKind::None;
                       });
    }
}

} // namespace Agni
