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
#include "sema/member_lookup.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/units.h"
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
        if (!a.constant)
        {
            continue; // a literal; a named one folds again on every check (its const
                      // may change)
        }
        auto& source = *unit.source;
        const std::string shown = "@" + a.space + "::" + a.name;
        Module* target = &unit.module;
        std::string member = *a.constant;
        if (auto selected = FindModuleMember(program, unit, member))
        {
            target = selected->first;
            member = selected->second;
        }
        const Constant* found = LookupConstantOrAbort(*target, member);
        if (!found || (target != &unit.module && !found->public_symbol))
        {
            return FailNonThrowing(source, "E0802",
                                   shown + " argument '" + *a.constant + "' names no visible const item",
                                   a.constant_span);
        }
        if (found->poisoned)
        {
            return SemaBailKind::Poisoned;
        }
        if (!found->type.integer() || !found->expr->constant || *found->expr->constant < 0 ||
            *found->expr->constant > std::numeric_limits<uint64_t>::max())
        {
            // A const folded from the annotated type's own layout (`const N =
            // size_of<S>()` on `S`'s directive) never folds: the layout waits on the
            // directive (a cycle).
            std::string message =
                shown + " argument '" + *a.constant + "' must be a const item with a non-negative integer value";
            if (found->type.integer() && !found->expr->constant)
            {
                message += " (a const computed from the annotated type's own layout, like "
                           "size_of<S>() on S, is a cycle and never folds)";
            }
            return FailNonThrowing(source, "E0802", message, a.constant_span);
        }
        const auto value = static_cast<uint64_t>(*found->expr->constant);
        const auto* entry = annotations::Find(a.space, a.name);
        if (entry && entry->argument == annotations::Argument::kBitWidth)
        {
            // H3.3a: the width range depends on the field type (CheckBitfield,
            // E0842).
        }
        else if (value == 0 || (value & (value - 1)) != 0 || value > annotations::kMaxAlignment)
        {
            return FailNonThrowing(source, "E0802",
                                   shown + " takes a power of two from 1 to 2^32; '" + *a.constant + "' is " +
                                       std::to_string(value),
                                   a.constant_span);
        }
        a.number = value;
    }
    return SemaBailKind::None;
}
} // namespace
void ResolveLayoutDirectives(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    // H3.1b3 (D702): named const directive arguments, before any field resolves
    // (a generic instance copies its template's directives then).
    for (size_t index : units.DeclarationOrder())
    {
        const ScopedUnitVisit visiting(program, program.units[index].get());
        auto& unit = program.units[index];
        for (auto& structure : unit->module.structures)
        {
            recovery.Check(*unit->source, structure,
                           [&]() -> SemaBailKind
                           {
                               if (const auto bail = FoldDirectiveConstants(program, *unit, structure.annotations);
                                   bail != SemaBailKind::None)
                               {
                                   return bail;
                               }
                               for (auto& field : structure.fields)
                               {
                                   if (const auto bail = FoldDirectiveConstants(program, *unit, field.annotations);
                                       bail != SemaBailKind::None)
                                   {
                                       return bail;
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
    const auto at = std::find_if(field.annotations.begin(), field.annotations.end(),
                                 [](const auto& a)
                                 {
                                     return a.space == "layout" && a.name == "bits";
                                 });
    if (at == field.annotations.end())
    {
        return SemaBailKind::None;
    }
    if (structure.c_union)
    {
        return FailNonThrowing(source, "E0801", "@layout::bits attaches to fields of struct, c struct", at->span);
    }
    if (std::any_of(field.annotations.begin(), field.annotations.end(),
                    [](const auto& a)
                    {
                        return a.space == "layout" && a.name == "align";
                    }))
    {
        // clang tests the unit straddle against the type's natural alignment, then
        // rounds the offset up to the explicit one; the engine does not model that
        // yet.
        return FailNonThrowing(source, "E0901", "'@layout::align' on a bitfield field is not modelled yet", at->span);
    }
    const auto width = at->number.value_or(0);
    const Type& t = field.type;
    if (t.form != Type::Named || (!t.integer() && t.name != "bool"))
    {
        return FailNonThrowing(
            source, "E0842",
            "@layout::bits needs an integer field type; field '" + field.name + "' has type " + display_type(t),
            at->span);
    }
    const auto limit = t.name == "bool" ? 1ULL : static_cast<unsigned long long>(t.bits());
    if (width == 0 || width > limit)
    {
        return FailNonThrowing(source, "E0842",
                               "@layout::bits(" + std::to_string(width) + ") on field '" + field.name + "' of type " +
                                   display_type(t) + " needs a width from 1 to " + std::to_string(limit),
                               at->span);
    }
    return SemaBailKind::None;
}

} // namespace Agni
