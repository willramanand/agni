#include "sema/passes/NominalSignatures.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "ir/record_layout.h"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/borrowed_results.h"
#include "sema/body/worker_context.h"
#include "sema/context.h"
#include "sema/generics/instance_borrows.h"
#include "sema/generics/type_parameters.h"
#include "sema/gpu_layout.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/passes/deprecation.h"
#include "sema/passes/deprecation_scope.h"
#include "sema/passes/error_wraps.h"
#include "sema/passes/LayoutDirectives.hpp"
#include "sema/passes/units.h"
#include "sema/types/c_representation.h"
#include "sema/types/enum_backing.h"
#include "sema/types/resolve.h"
#include "source/SourceFile.hpp"
#include "syntax/Annotations.hpp"

namespace Agni
{

namespace
{
// R4c c5: a generic struct / enum template's own fields resolve with its
// parameters opaque.
class TemplateFields
{
    Program& program;
    const std::vector<GenericParam>* outer;

public:
    TemplateFields(Program& owner, const std::vector<GenericParam>& generics)
        : program(owner), outer(ActiveTypeParameters(owner))
    {
        if (!generics.empty())
        {
            SetActiveTypeParameters(program, &generics);
        }
        if (!active_body_ctx)
        {
            ++program.template_fields;
        }
    }
    TemplateFields(const TemplateFields&) = delete;
    TemplateFields& operator=(const TemplateFields&) = delete;
    ~TemplateFields()
    {
        SetActiveTypeParameters(program, outer);
        if (!active_body_ctx)
        {
            --program.template_fields;
        }
    }
};
} // namespace
void ResolveNominalSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    for (size_t index : units.DeclarationOrder())
    {
        const ScopedUnitVisit visiting(program, program.units[index].get());
        auto& unit = program.units[index];
        for (auto& structure : unit->module.structures)
        {
            recovery.Check(
                *unit->source, structure,
                [&]() -> SemaBailKind
                {
                    const DeprecatedSuppressGuard struct_dep(FindDeprecation(structure.annotations).has_value());
                    TemplateFields scope(program, structure.generics);
                    const std::string c_kind = structure.c_union ? "c union" : "c struct";
                    // H9.3d (D-C398): a generic `c struct` (COM objects: `com::Object<V,
                    // T>`) keeps C field order per instance; a bare type parameter field
                    // takes its argument's own layout, so an instance never crosses C by
                    // value (IsCCompatible). Unions and layout controls stay non-generic.
                    const bool generic_c = structure.c_layout && !structure.generics.empty();
                    if (generic_c && (structure.c_union || structure.distinct))
                    {
                        return FailNonThrowing(*unit->source, "E0609", "a " + c_kind + " cannot be generic",
                                               structure.span);
                    }
                    else if (generic_c && (!structure.annotations.empty() || layout::HasBitfields(structure)))
                    {
                        return FailNonThrowing(*unit->source, "E0609",
                                               "a generic c struct takes no layout annotations or "
                                               "bit-fields",
                                               structure.span);
                    }
                    if (structure.c_union && structure.fields.empty())
                    {
                        return FailNonThrowing(*unit->source, "E0609", "a c union needs at least one member (C)",
                                               structure.span);
                    }
                    std::set<std::string> fields;
                    for (auto& field : structure.fields)
                    {
                        const DeprecatedSuppressGuard field_dep(FindDeprecation(field.annotations).has_value());
                        if (!fields.insert(field.name).second)
                        {
                            return FailNonThrowing(*unit->source, "E0101", "duplicate field '" + field.name + "'",
                                                   field.span);
                        }
                        field.type = ResolveType(program, *unit, field.type, field.span);
                        if (HasThreadBail())
                        {
                            return CurrentThreadBail();
                        }
                        // R4b b6 (spec 6): borrowed fields only in a `ref struct`; a ref
                        // struct value only in another ref struct (E0207).
                        const auto fail_ref_struct_field =
                            [&](diagnostic_rules::Rule rule, std::string msg, std::string note) -> SemaBailKind
                        {
                            auto d = diagnostic_rules::error(*unit->source, rule, field.span, std::move(msg),
                                                             "declare-field", std::move(note));
                            auto& facts = *d.m_Facts;
                            facts.m_Place = structure.name + "." + field.name;
                            if (structure.span.m_Start < structure.span.m_End &&
                                structure.span.m_End <= unit->source->m_Text.size())
                            {
                                facts.m_Origin.push_back({"declaration", unit->source->Locate(structure.span),
                                                        "the containing structure is declared here"});
                                if (!structure.c_layout)
                                {
                                    const std::string& text = unit->source->m_Text;
                                    const size_t limit = std::min(field.span.m_Start, structure.span.m_End);
                                    auto is_ident = [](unsigned char ch)
                                    {
                                        return std::isalnum(ch) || ch == '_';
                                    };
                                    for (size_t pos = structure.span.m_Start; pos + 6 <= limit; ++pos)
                                    {
                                        if (text.compare(pos, 6, "struct") == 0 &&
                                            (pos == 0 || !is_ident(static_cast<unsigned char>(text[pos - 1]))) &&
                                            (pos + 6 == text.size() ||
                                             !is_ident(static_cast<unsigned char>(text[pos + 6]))))
                                        {
                                            const auto hash = program.check_index
                                                                  ? program.check_index->EditHash(*unit->source)
                                                                  : sha256_hex(text);
                                            auto& fix = facts.m_Reviews.emplace_back("Add 'ref' to struct declaration",
                                                                                   unit->source->m_Path, hash);
                                            fix.m_Edits.push_back({{pos, pos}, "ref "});
                                            break;
                                        }
                                    }
                                }
                            }
                            return RecordStop(*unit->source, std::move(d));
                        };
                        if (!structure.ref_struct && FieldLiterallyBorrows(program, field.type) &&
                            field.type.contains_ref_struct())
                        {
                            return fail_ref_struct_field(
                                diagnostic_rules::storage_nested_ref_struct,
                                "a ref struct can only be a field of another ref struct" +
                                    BorrowedInstanceNote(program, field.type),
                                "Keep the view local or declare the containing structure as a "
                                "`ref "
                                "struct`.");
                        }
                        else if (!structure.ref_struct && FieldLiterallyBorrows(program, field.type) &&
                                 stores_borrow(field.type))
                        {
                            return fail_ref_struct_field(
                                diagnostic_rules::storage_borrowed_field,
                                "borrowed references can only be stored in ref struct fields",
                                "Declare a `ref struct` for borrowed fields or store an owned "
                                "value.");
                        }
                        else if (structure.ref_struct && structure.c_layout)
                        {
                            auto d = diagnostic_rules::error(
                                *unit->source, diagnostic_rules::storage_borrowed_layout, field.span,
                                "a ref struct cannot have C layout", "declare-field",
                                "Keep the borrowed view separate from the C layout.");
                            d.m_Facts->m_Place = structure.name + "." + field.name;
                            if (structure.span.m_Start < structure.span.m_End &&
                                structure.span.m_End <= unit->source->m_Text.size())
                            {
                                d.m_Facts->m_Origin.push_back({"declaration", unit->source->Locate(structure.span),
                                                           "the containing structure is declared here"});
                            }
                            return RecordStop(*unit->source, std::move(d));
                        }
                        else if (ReferencesBorrowing(field.type))
                        {
                            // R4b b7 (D745): two-level loans exist only for parameters and
                            // locals; a field `&N` of ref struct N is self-referential.
                            const bool self = field.type.reference() && field.type.element->name.str() ==
                                                                            unit->module.name + '.' + structure.name;
                            auto d = diagnostic_rules::error(
                                *unit->source,
                                self ? diagnostic_rules::storage_self_reference
                                     : diagnostic_rules::storage_ref_struct_reference,
                                field.span,
                                self ? "a ref struct cannot reference itself"
                                     : "a ref struct field cannot reference a ref struct",
                                "declare-field",
                                "Keep the owner and view separate. Borrow the underlying data "
                                "directly.");
                            d.m_Facts->m_Place = structure.name + "." + field.name;
                            if (structure.span.m_Start < structure.span.m_End &&
                                structure.span.m_End <= unit->source->m_Text.size())
                            {
                                d.m_Facts->m_Origin.push_back({"declaration", unit->source->Locate(structure.span),
                                                           "the containing structure is declared here"});
                            }
                            return RecordStop(*unit->source, std::move(d));
                        }
                        if (field.type.name == "void")
                        {
                            return FailNonThrowing(*unit->source, "E0102", "struct fields cannot have type void",
                                                   field.span);
                        }
                        if (const auto bail = CheckBitfield(*unit->source, structure, field);
                            bail != SemaBailKind::None)
                        {
                            return bail;
                        }
                        layout::GpuFieldCheck(program, *unit->source, structure, field);
                        const bool bare_parameter =
                            generic_c &&
                            (field.type.form == Type::Parameter ||
                             (!field.type.args && std::ranges::any_of(structure.generics,
                                                                      [&](const GenericParam& g)
                                                                      {
                                                                          return field.type.name.str() == g.name;
                                                                      })));
                        if (structure.c_layout && !bare_parameter && !IsCCompatible(program, field.type))
                        {
                            return FailNonThrowing(
                                *unit->source, "E0609",
                                field.type.is_tuple_type()
                                    ? c_kind + " field '" + field.name + "' has tuple type " +
                                          display_type(field.type) + "; use a `c struct`"
                                    : c_kind + " field '" + field.name + "' has type " + display_type(field.type) +
                                          ", which has no C layout (use fixed-width numbers, "
                                          "raw "
                                          "pointers, fixed arrays or a c struct / c union)",
                                field.span);
                        }
                    }
                    return SemaBailKind::None;
                });
        }
        for (auto& enumeration : unit->module.enumerations)
        {
            recovery.Check(
                *unit->source, enumeration,
                [&]() -> SemaBailKind
                {
                    const DeprecatedSuppressGuard enum_dep(FindDeprecation(enumeration.annotations).has_value());
                    TemplateFields scope(program, enumeration.generics);
                    if (enumeration.variants.empty())
                    {
                        return FailNonThrowing(*unit->source, "E0102", "an enum requires at least one variant",
                                               enumeration.span);
                    }
                    // Representation bound only: the tag is an i32.
                    if (enumeration.variants.size() > static_cast<size_t>(INT32_MAX))
                    {
                        return FailNonThrowing(*unit->source, "E0002", "an enum exceeds 2^31 - 1 variants (i32 tag)",
                                               enumeration.span);
                    }
                    if (enumeration.repr_type)
                    {
                        *enumeration.repr_type =
                            ResolveType(program, *unit, *enumeration.repr_type, enumeration.repr_span);
                        if (HasThreadBail())
                        {
                            return CurrentThreadBail();
                        }
                        if (!IsBackingInteger(*enumeration.repr_type))
                        {
                            return FailNonThrowing(*unit->source, "E0102",
                                                   "enum '" + enumeration.name +
                                                       "' backing type must be a fixed-width integer "
                                                       "(u8, i8, u16, i16, u32, i32, u64, i64), not " +
                                                       display_type(*enumeration.repr_type),
                                                   enumeration.repr_span);
                        }
                        if (!enumeration.generics.empty())
                        {
                            return FailNonThrowing(*unit->source, "E0901",
                                                   "generic integer-backed enums are not supported", enumeration.span);
                        }
                        if (enumeration.ref_enum)
                        {
                            return FailNonThrowing(*unit->source, "E0102",
                                                   "`ref enum` cannot have an integer backing type", enumeration.span);
                        }
                        if (enumeration.linear)
                        {
                            return FailNonThrowing(*unit->source, "E0102",
                                                   "`linear enum` cannot have an integer backing type",
                                                   enumeration.span);
                        }
                    }
                    std::set<std::string> names;
                    for (auto& variant : enumeration.variants)
                    {
                        annotations::DeprecationInfo var_dep_info;
                        const bool var_dep =
                            unit->source && annotations::ParseLeadingDeprecation(unit->source->m_Text, variant.span.m_Start,
                                                                                 variant.span.m_End, var_dep_info);
                        const DeprecatedSuppressGuard var_dep_guard(var_dep);
                        if (!names.insert(variant.name).second)
                        {
                            return FailNonThrowing(*unit->source, "E0101",
                                                   "duplicate enum variant '" + variant.name + "'", variant.span);
                        }
                        if (enumeration.repr_type && (!variant.fields.empty() || variant.wraps))
                        {
                            return FailNonThrowing(*unit->source, "E0102",
                                                   "integer-backed enum '" + enumeration.name +
                                                       "' cannot have payload variants ('" + variant.name + "')",
                                                   variant.span);
                        }
                        if (!enumeration.repr_type && variant.discriminant)
                        {
                            return FailNonThrowing(*unit->source, "E0102",
                                                   "explicit discriminant on '" + variant.name +
                                                       "' requires an integer backing type (e.g. `enum " +
                                                       enumeration.name + ": u32`)",
                                                   variant.discriminant->span);
                        }
                        std::set<std::string> fields;
                        for (auto& field : variant.fields)
                        {
                            if (!fields.insert(field.name).second)
                            {
                                return FailNonThrowing(*unit->source, "E0101", "duplicate enum payload field",
                                                       field.span);
                            }
                            field.type = ResolveType(program, *unit, field.type, field.span);
                            if (HasThreadBail())
                            {
                                return CurrentThreadBail();
                            }
                            if (variant.wraps)
                            {
                                if (const auto bail = CheckWrapTarget(*unit->source, field);
                                    bail != SemaBailKind::None)
                                {
                                    return bail;
                                }
                            }
                            if (enumeration.ref_enum)
                            {
                                // R4-13 (D948): a ref enum payload may borrow, as a ref
                                // struct field.
                            }
                            else if (FieldLiterallyBorrows(program, field.type) && field.type.contains_ref_struct())
                            {
                                // DF.3a nit: a `<ref T>` value is not spelled a ref struct.
                                const Type* leaf = &field.type;
                                while (!leaf->borrow_parameter() && !leaf->ref_struct() && leaf->element)
                                {
                                    leaf = leaf->error && leaf->error->contains_ref_struct() ? leaf->error.get()
                                                                                             : leaf->element.get();
                                }
                                auto d = diagnostic_rules::error(
                                    *unit->source, diagnostic_rules::storage_ref_payload, field.span,
                                    leaf->borrow_parameter() ? "a `ref T` value cannot be stored in a plain enum "
                                                               "payload; declare `ref enum`"
                                                             : "a ref struct cannot be stored in a plain enum "
                                                               "payload; declare `ref enum`" +
                                                                   BorrowedInstanceNote(program, field.type),
                                    "declare-payload",
                                    "Use a `ref enum` for a borrowed payload or store owned "
                                    "data.");
                                d.m_Facts->m_Place = variant.name + "." + field.name;
                                if (variant.span.m_Start < variant.span.m_End &&
                                    variant.span.m_End <= unit->source->m_Text.size())
                                {
                                    d.m_Facts->m_Origin.push_back({"declaration", unit->source->Locate(variant.span),
                                                               "the containing variant is declared here"});
                                }
                                return RecordStop(*unit->source, std::move(d));
                            }
                            else if (FieldLiterallyBorrows(program, field.type) && stores_borrow(field.type))
                            {
                                auto d = diagnostic_rules::error(
                                    *unit->source, diagnostic_rules::storage_borrowed_payload, field.span,
                                    "borrowed references cannot be stored in plain enum "
                                    "payloads; declare `ref enum`",
                                    "declare-payload",
                                    "Use a `ref enum` for a borrowed payload or store owned "
                                    "data.");
                                d.m_Facts->m_Place = variant.name + "." + field.name;
                                if (variant.span.m_Start < variant.span.m_End &&
                                    variant.span.m_End <= unit->source->m_Text.size())
                                {
                                    d.m_Facts->m_Origin.push_back({"declaration", unit->source->Locate(variant.span),
                                                               "the containing variant is declared here"});
                                }
                                return RecordStop(*unit->source, std::move(d));
                            }
                            if (field.type.name == "void")
                            {
                                return FailNonThrowing(*unit->source, "E0102",
                                                       "enum payload fields cannot have type void", field.span);
                            }
                        }
                    }
                    return CheckWraps(*unit->source, enumeration);
                });
        }
    }
}

} // namespace Agni
