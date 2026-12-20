#include "sema/passes/LayoutDirectives.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Units.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

namespace Agni
{

namespace
{
// H3.1b3 (D702, D692 leftover): folds the named const arguments of `directives`
// (`@layout:: align(PAGE)`) into `number` with the parser's literal range
// rules; E0802 when the name is no folded non-negative integer const of the
// argument's range. Constants are checked first.
auto FoldDirectiveConstants(Program& program, Unit& unit, std::vector<BuiltinAnnotation>& directives) -> SemaBailKind
{
    for (auto& a : directives)
    {
        if (!a.m_Constant)
        {
            continue; // a literal; a named one folds again on every check (its const
                      // may change)
        }
        auto& source = *unit.m_Source;
        const std::string k_Shown = "@" + a.m_Space + "::" + a.m_Name;
        const Module* target = &unit.m_Module;
        std::string member = *a.m_Constant;
        if (auto selected = FindModuleMember(program, unit, member))
        {
            target = selected->first;
            member = selected->second;
        }
        const Constant* found = LookupConstantOrAbort(*target, member);
        if (!found || (target != &unit.m_Module && !found->m_PublicSymbol))
        {
            return FailNonThrowing(source, "E0802",
                                   k_Shown + " argument '" + *a.m_Constant + "' names no visible const item",
                                   a.m_ConstantSpan);
        }
        if (found->m_Poisoned)
        {
            return SemaBailKind::Poisoned;
        }
        if (!found->m_Type.Integer() || !found->m_Expr->m_Constant || *found->m_Expr->m_Constant < 0 ||
            *found->m_Expr->m_Constant > std::numeric_limits<uint64_t>::max())
        {
            // A const folded from the annotated type's own layout (`const N =
            // size_of<S>()` on `S`'s directive) never folds: the layout waits on the
            // directive (a cycle).
            std::string message =
                k_Shown + " argument '" + *a.m_Constant + "' must be a const item with a non-negative integer value";
            if (found->m_Type.Integer() && !found->m_Expr->m_Constant)
            {
                message += " (a const computed from the annotated type's own layout, like "
                           "size_of<S>() on S, is a cycle and never folds)";
            }
            return FailNonThrowing(source, "E0802", message, a.m_ConstantSpan);
        }
        const auto k_Value = static_cast<uint64_t>(*found->m_Expr->m_Constant);
        const auto* entry = Annotations::Find(a.m_Space, a.m_Name);
        if (entry && entry->m_Argument == Annotations::Argument::BitWidth)
        {
            // H3.3a: the width range depends on the field type (CheckBitfield,
            // E0842).
        }
        else if (k_Value == 0 || (k_Value & (k_Value - 1)) != 0 || k_Value > Annotations::k_MaxAlignment)
        {
            return FailNonThrowing(source, "E0802",
                                   k_Shown + " takes a power of two from 1 to 2^32; '" + *a.m_Constant + "' is " +
                                       std::to_string(k_Value),
                                   a.m_ConstantSpan);
        }
        a.m_Number = k_Value;
    }
    return SemaBailKind::None;
}
} // namespace
void ResolveLayoutDirectives(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    // H3.1b3 (D702): named const directive arguments, before any field resolves
    // (a generic instance copies its template's directives then).
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = program.m_Units[k_Index];
        for (auto& structure : unit->m_Module.m_Structures)
        {
            recovery.Check(*unit->m_Source, structure,
                           [&]() -> SemaBailKind
                           {
                               if (const auto k_Bail = FoldDirectiveConstants(program, *unit, structure.m_Annotations);
                                   k_Bail != SemaBailKind::None)
                               {
                                   return k_Bail;
                               }
                               for (auto& field : structure.m_Fields)
                               {
                                   if (const auto k_Bail = FoldDirectiveConstants(program, *unit, field.m_Annotations);
                                       k_Bail != SemaBailKind::None)
                                   {
                                       return k_Bail;
                                   }
                               }
                               return SemaBailKind::None;
                           });
        }
    }
}
// H3.3a (history.md#layout-control "Bitfields", L8, L20): `@layout::bits(W)` on
// a struct / `c struct` field of an integer type with 1 <= W <= its width
// (`bool`: W = 1), else E0842. Native and packed records share the target's C
// rule (H3.3b, D-C58, D814); a c union member takes none (E0801).
auto CheckBitfield(Source& source, const Structure& structure, const Field& field) -> SemaBailKind
{
    const auto k_At = std::find_if(field.m_Annotations.begin(), field.m_Annotations.end(),
                                   [](const auto& a)
                                   {
                                       return a.m_Space == "layout" && a.m_Name == "bits";
                                   });
    if (k_At == field.m_Annotations.end())
    {
        return SemaBailKind::None;
    }
    if (structure.m_CUnion)
    {
        return FailNonThrowing(source, "E0801", "@layout::bits attaches to fields of struct, c struct", k_At->m_Span);
    }
    if (std::any_of(field.m_Annotations.begin(), field.m_Annotations.end(),
                    [](const auto& a)
                    {
                        return a.m_Space == "layout" && a.m_Name == "align";
                    }))
    {
        // clang tests the unit straddle against the type's natural alignment, then
        // rounds the offset up to the explicit one; the engine does not model that
        // yet.
        return FailNonThrowing(source, "E0901", "'@layout::align' on a bitfield field is not modelled yet",
                               k_At->m_Span);
    }
    const auto k_Width = k_At->m_Number.value_or(0);
    const Type& t = field.m_Type;
    if (t.m_Form != Type::Form::Named || (!t.Integer() && t.m_Name != "bool"))
    {
        return FailNonThrowing(source, "E0842",
                               "@layout::bits needs an integer field type; field '" + field.m_Name + "' has type " +
                                   DisplayType(t),
                               k_At->m_Span);
    }
    const auto k_Limit = t.m_Name == "bool" ? 1ULL : static_cast<unsigned long long>(t.Bits());
    if (k_Width == 0 || k_Width > k_Limit)
    {
        return FailNonThrowing(source, "E0842",
                               "@layout::bits(" + std::to_string(k_Width) + ") on field '" + field.m_Name +
                                   "' of type " + DisplayType(t) + " needs a width from 1 to " +
                                   std::to_string(k_Limit),
                               k_At->m_Span);
    }
    return SemaBailKind::None;
}

} // namespace Agni
