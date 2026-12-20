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
#include "sema/body/BorrowedResults.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/Context.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/TypeParameters.hpp"
#include "sema/GpuLayout.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/passes/ErrorWraps.hpp"
#include "sema/passes/LayoutDirectives.hpp"
#include "sema/passes/Units.hpp"
#include "sema/types/CRepresentation.hpp"
#include "sema/types/EnumBacking.hpp"
#include "sema/types/Resolve.hpp"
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
    Program& m_Program;
    const std::vector<GenericParam>* m_Outer;

public:
    TemplateFields(Program& owner, const std::vector<GenericParam>& generics)
        : m_Program(owner), m_Outer(ActiveTypeParameters(owner))
    {
        if (!generics.empty())
        {
            SetActiveTypeParameters(m_Program, &generics);
        }
        if (!g_ActiveBodyCtx)
        {
            ++m_Program.m_TemplateFields;
        }
    }
    TemplateFields(const TemplateFields&) = delete;
    auto operator=(const TemplateFields&) -> TemplateFields& = delete;
    ~TemplateFields()
    {
        SetActiveTypeParameters(m_Program, m_Outer);
        if (!g_ActiveBodyCtx)
        {
            --m_Program.m_TemplateFields;
        }
    }
};
} // namespace
void ResolveNominalSignatures(Program& program, const PhaseUnits& units, DeclarationRecovery& recovery)
{
    for (const size_t k_Index : units.DeclarationOrder())
    {
        const ScopedUnitVisit k_Visiting(program, program.m_Units[k_Index].get());
        auto& unit = program.m_Units[k_Index];
        for (auto& structure : unit->m_Module.m_Structures)
        {
            recovery.Check(
                *unit->m_Source, structure,
                [&]() -> SemaBailKind
                {
                    const DeprecatedSuppressGuard k_StructDep(FindDeprecation(structure.m_Annotations).has_value());
                    const TemplateFields k_Scope(program, structure.m_Generics);
                    const std::string k_CKind = structure.m_CUnion ? "c union" : "c struct";
                    // H9.3d (D-C398): a generic `c struct` (COM objects: `com::Object<V,
                    // T>`) keeps C field order per instance; a bare type parameter field
                    // takes its argument's own layout, so an instance never crosses C by
                    // value (IsCCompatible). Unions and layout controls stay non-generic.
                    const bool k_GenericC = structure.m_CLayout && !structure.m_Generics.empty();
                    if (k_GenericC && (structure.m_CUnion || structure.m_Distinct))
                    {
                        return FailNonThrowing(*unit->m_Source, "E0609", "a " + k_CKind + " cannot be generic",
                                               structure.m_Span);
                    }
                    if (k_GenericC && (!structure.m_Annotations.empty() || Layout::HasBitfields(structure)))
                    {
                        return FailNonThrowing(*unit->m_Source, "E0609",
                                               "a generic c struct takes no layout annotations or "
                                               "bit-fields",
                                               structure.m_Span);
                    }
                    if (structure.m_CUnion && structure.m_Fields.empty())
                    {
                        return FailNonThrowing(*unit->m_Source, "E0609", "a c union needs at least one member (C)",
                                               structure.m_Span);
                    }
                    std::set<std::string> fields;
                    for (auto& field : structure.m_Fields)
                    {
                        const DeprecatedSuppressGuard k_FieldDep(FindDeprecation(field.m_Annotations).has_value());
                        if (!fields.insert(field.m_Name).second)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0101", "duplicate field '" + field.m_Name + "'",
                                                   field.m_Span);
                        }
                        field.m_Type = ResolveType(program, *unit, field.m_Type, field.m_Span);
                        if (HasThreadBail())
                        {
                            return CurrentThreadBail();
                        }
                        // R4b b6 (spec 6): borrowed fields only in a `ref struct`; a ref
                        // struct value only in another ref struct (E0207).
                        const auto k_FailRefStructField = [&](DiagnosticRules::Rule rule, const std::string& msg,
                                                              const std::string& note) -> SemaBailKind
                        {
                            auto d = DiagnosticRules::error(*unit->m_Source, rule, field.m_Span, std::move(msg),
                                                            "declare-field", std::move(note));
                            auto& facts = *d.m_Facts;
                            facts.m_Place = structure.m_Name + "." + field.m_Name;
                            if (structure.m_Span.m_Start < structure.m_Span.m_End &&
                                structure.m_Span.m_End <= unit->m_Source->m_Text.size())
                            {
                                facts.m_Origin.push_back({"declaration", unit->m_Source->Locate(structure.m_Span),
                                                          "the containing structure is declared here"});
                                if (!structure.m_CLayout)
                                {
                                    const std::string& text = unit->m_Source->m_Text;
                                    const size_t k_Limit = std::min(field.m_Span.m_Start, structure.m_Span.m_End);
                                    const auto k_IsIdent = [](unsigned char ch)
                                    {
                                        return std::isalnum(ch) || ch == '_';
                                    };
                                    for (size_t pos = structure.m_Span.m_Start; pos + 6 <= k_Limit; ++pos)
                                    {
                                        if (text.compare(pos, 6, "struct") == 0 &&
                                            (pos == 0 || !k_IsIdent(static_cast<unsigned char>(text[pos - 1]))) &&
                                            (pos + 6 == text.size() ||
                                             !k_IsIdent(static_cast<unsigned char>(text[pos + 6]))))
                                        {
                                            const auto k_Hash = program.m_CheckIndex
                                                                    ? program.m_CheckIndex->EditHash(*unit->m_Source)
                                                                    : sha256_hex(text);
                                            auto& fix = facts.m_Reviews.emplace_back("Add 'ref' to struct declaration",
                                                                                     unit->m_Source->m_Path, k_Hash);
                                            fix.m_Edits.push_back({{pos, pos}, "ref "});
                                            break;
                                        }
                                    }
                                }
                            }
                            return RecordStop(*unit->m_Source, std::move(d));
                        };
                        if (!structure.m_RefStruct && FieldLiterallyBorrows(program, field.m_Type) &&
                            field.m_Type.ContainsRefStruct())
                        {
                            return k_FailRefStructField(DiagnosticRules::storage_nested_ref_struct,
                                                        "a ref struct can only be a field of another ref struct" +
                                                            BorrowedInstanceNote(program, field.m_Type),
                                                        "Keep the view local or declare the containing structure as a "
                                                        "`ref "
                                                        "struct`.");
                        }
                        if (!structure.m_RefStruct && FieldLiterallyBorrows(program, field.m_Type) &&
                            StoresBorrow(field.m_Type))
                        {
                            return k_FailRefStructField(DiagnosticRules::storage_borrowed_field,
                                                        "borrowed references can only be stored in ref struct fields",
                                                        "Declare a `ref struct` for borrowed fields or store an owned "
                                                        "value.");
                        }
                        else if (structure.m_RefStruct && structure.m_CLayout)
                        {
                            auto d = DiagnosticRules::error(*unit->m_Source, DiagnosticRules::storage_borrowed_layout,
                                                            field.m_Span, "a ref struct cannot have C layout",
                                                            "declare-field",
                                                            "Keep the borrowed view separate from the C layout.");
                            d.m_Facts->m_Place = structure.m_Name + "." + field.m_Name;
                            if (structure.m_Span.m_Start < structure.m_Span.m_End &&
                                structure.m_Span.m_End <= unit->m_Source->m_Text.size())
                            {
                                d.m_Facts->m_Origin.push_back({"declaration", unit->m_Source->Locate(structure.m_Span),
                                                               "the containing structure is declared here"});
                            }
                            return RecordStop(*unit->m_Source, std::move(d));
                        }
                        else if (ReferencesBorrowing(field.m_Type))
                        {
                            // R4b b7 (D745): two-level loans exist only for parameters and
                            // locals; a field `&N` of ref struct N is self-referential.
                            const bool k_Self =
                                field.m_Type.Reference() &&
                                field.m_Type.m_Element->m_Name.Str() == unit->m_Module.m_Name + '.' + structure.m_Name;
                            auto d =
                                DiagnosticRules::error(*unit->m_Source,
                                                       k_Self ? DiagnosticRules::storage_self_reference
                                                              : DiagnosticRules::storage_ref_struct_reference,
                                                       field.m_Span,
                                                       k_Self ? "a ref struct cannot reference itself"
                                                              : "a ref struct field cannot reference a ref struct",
                                                       "declare-field",
                                                       "Keep the owner and view separate. Borrow the underlying data "
                                                       "directly.");
                            d.m_Facts->m_Place = structure.m_Name + "." + field.m_Name;
                            if (structure.m_Span.m_Start < structure.m_Span.m_End &&
                                structure.m_Span.m_End <= unit->m_Source->m_Text.size())
                            {
                                d.m_Facts->m_Origin.push_back({"declaration", unit->m_Source->Locate(structure.m_Span),
                                                               "the containing structure is declared here"});
                            }
                            return RecordStop(*unit->m_Source, std::move(d));
                        }
                        if (field.m_Type.m_Name == "void")
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102", "struct fields cannot have type void",
                                                   field.m_Span);
                        }
                        if (const auto k_Bail = CheckBitfield(*unit->m_Source, structure, field);
                            k_Bail != SemaBailKind::None)
                        {
                            return k_Bail;
                        }
                        Layout::GpuFieldCheck(program, *unit->m_Source, structure, field);
                        const bool k_BareParameter =
                            k_GenericC && (field.m_Type.m_Form == Type::Form::Parameter ||
                                           (!field.m_Type.m_Args &&
                                            std::ranges::any_of(structure.m_Generics,
                                                                [&](const GenericParam& g)
                                                                {
                                                                    return field.m_Type.m_Name.Str() == g.m_Name;
                                                                })));
                        if (structure.m_CLayout && !k_BareParameter && !IsCCompatible(program, field.m_Type))
                        {
                            return FailNonThrowing(*unit->m_Source, "E0609",
                                                   field.m_Type.IsTupleType()
                                                       ? k_CKind + " field '" + field.m_Name + "' has tuple type " +
                                                             DisplayType(field.m_Type) + "; use a `c struct`"
                                                       : k_CKind + " field '" + field.m_Name + "' has type " +
                                                             DisplayType(field.m_Type) +
                                                             ", which has no C layout (use fixed-width numbers, "
                                                             "raw "
                                                             "pointers, fixed arrays or a c struct / c union)",
                                                   field.m_Span);
                        }
                    }
                    return SemaBailKind::None;
                });
        }
        for (auto& enumeration : unit->m_Module.m_Enumerations)
        {
            recovery.Check(
                *unit->m_Source, enumeration,
                [&]() -> SemaBailKind
                {
                    const DeprecatedSuppressGuard k_EnumDep(FindDeprecation(enumeration.m_Annotations).has_value());
                    const TemplateFields k_Scope(program, enumeration.m_Generics);
                    if (enumeration.m_Variants.empty())
                    {
                        return FailNonThrowing(*unit->m_Source, "E0102", "an enum requires at least one variant",
                                               enumeration.m_Span);
                    }
                    // Representation bound only: the tag is an i32.
                    if (enumeration.m_Variants.size() > static_cast<size_t>(INT32_MAX))
                    {
                        return FailNonThrowing(*unit->m_Source, "E0002", "an enum exceeds 2^31 - 1 variants (i32 tag)",
                                               enumeration.m_Span);
                    }
                    if (enumeration.m_ReprType)
                    {
                        *enumeration.m_ReprType =
                            ResolveType(program, *unit, *enumeration.m_ReprType, enumeration.m_ReprSpan);
                        if (HasThreadBail())
                        {
                            return CurrentThreadBail();
                        }
                        if (!IsBackingInteger(*enumeration.m_ReprType))
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "enum '" + enumeration.m_Name +
                                                       "' backing type must be a fixed-width integer "
                                                       "(u8, i8, u16, i16, u32, i32, u64, i64), not " +
                                                       DisplayType(*enumeration.m_ReprType),
                                                   enumeration.m_ReprSpan);
                        }
                        if (!enumeration.m_Generics.empty())
                        {
                            return FailNonThrowing(*unit->m_Source, "E0901",
                                                   "generic integer-backed enums are not supported",
                                                   enumeration.m_Span);
                        }
                        if (enumeration.m_RefEnum)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "`ref enum` cannot have an integer backing type",
                                                   enumeration.m_Span);
                        }
                        if (enumeration.m_Linear)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "`linear enum` cannot have an integer backing type",
                                                   enumeration.m_Span);
                        }
                    }
                    std::set<std::string> names;
                    for (auto& variant : enumeration.m_Variants)
                    {
                        Annotations::DeprecationInfo varDepInfo;
                        const bool k_VarDep = unit->m_Source && Annotations::ParseLeadingDeprecation(
                                                                    unit->m_Source->m_Text, variant.m_Span.m_Start,
                                                                    variant.m_Span.m_End, varDepInfo);
                        const DeprecatedSuppressGuard k_VarDepGuard(k_VarDep);
                        if (!names.insert(variant.m_Name).second)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0101",
                                                   "duplicate enum variant '" + variant.m_Name + "'", variant.m_Span);
                        }
                        if (enumeration.m_ReprType && (!variant.m_Fields.empty() || variant.m_Wraps))
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "integer-backed enum '" + enumeration.m_Name +
                                                       "' cannot have payload variants ('" + variant.m_Name + "')",
                                                   variant.m_Span);
                        }
                        if (!enumeration.m_ReprType && variant.m_Discriminant)
                        {
                            return FailNonThrowing(*unit->m_Source, "E0102",
                                                   "explicit discriminant on '" + variant.m_Name +
                                                       "' requires an integer backing type (e.g. `enum " +
                                                       enumeration.m_Name + ": u32`)",
                                                   variant.m_Discriminant->m_Span);
                        }
                        std::set<std::string> fields;
                        for (auto& field : variant.m_Fields)
                        {
                            if (!fields.insert(field.m_Name).second)
                            {
                                return FailNonThrowing(*unit->m_Source, "E0101", "duplicate enum payload field",
                                                       field.m_Span);
                            }
                            field.m_Type = ResolveType(program, *unit, field.m_Type, field.m_Span);
                            if (HasThreadBail())
                            {
                                return CurrentThreadBail();
                            }
                            if (variant.m_Wraps)
                            {
                                if (const auto k_Bail = CheckWrapTarget(*unit->m_Source, field);
                                    k_Bail != SemaBailKind::None)
                                {
                                    return k_Bail;
                                }
                            }
                            if (enumeration.m_RefEnum)
                            {
                                // R4-13 (D948): a ref enum payload may borrow, as a ref
                                // struct field.
                            }
                            else if (FieldLiterallyBorrows(program, field.m_Type) && field.m_Type.ContainsRefStruct())
                            {
                                // DF.3a nit: a `<ref T>` value is not spelled a ref struct.
                                const Type* leaf = &field.m_Type;
                                while (!leaf->BorrowParameter() && !leaf->RefStruct() && leaf->m_Element)
                                {
                                    leaf = leaf->m_Error && leaf->m_Error->ContainsRefStruct() ? leaf->m_Error.get()
                                                                                               : leaf->m_Element.get();
                                }
                                auto d = DiagnosticRules::error(
                                    *unit->m_Source, DiagnosticRules::storage_ref_payload, field.m_Span,
                                    leaf->BorrowParameter() ? "a `ref T` value cannot be stored in a plain enum "
                                                              "payload; declare `ref enum`"
                                                            : "a ref struct cannot be stored in a plain enum "
                                                              "payload; declare `ref enum`" +
                                                                  BorrowedInstanceNote(program, field.m_Type),
                                    "declare-payload",
                                    "Use a `ref enum` for a borrowed payload or store owned "
                                    "data.");
                                d.m_Facts->m_Place = variant.m_Name + "." + field.m_Name;
                                if (variant.m_Span.m_Start < variant.m_Span.m_End &&
                                    variant.m_Span.m_End <= unit->m_Source->m_Text.size())
                                {
                                    d.m_Facts->m_Origin.push_back({"declaration",
                                                                   unit->m_Source->Locate(variant.m_Span),
                                                                   "the containing variant is declared here"});
                                }
                                return RecordStop(*unit->m_Source, std::move(d));
                            }
                            else if (FieldLiterallyBorrows(program, field.m_Type) && StoresBorrow(field.m_Type))
                            {
                                auto d = DiagnosticRules::error(
                                    *unit->m_Source, DiagnosticRules::storage_borrowed_payload, field.m_Span,
                                    "borrowed references cannot be stored in plain enum "
                                    "payloads; declare `ref enum`",
                                    "declare-payload",
                                    "Use a `ref enum` for a borrowed payload or store owned "
                                    "data.");
                                d.m_Facts->m_Place = variant.m_Name + "." + field.m_Name;
                                if (variant.m_Span.m_Start < variant.m_Span.m_End &&
                                    variant.m_Span.m_End <= unit->m_Source->m_Text.size())
                                {
                                    d.m_Facts->m_Origin.push_back({"declaration",
                                                                   unit->m_Source->Locate(variant.m_Span),
                                                                   "the containing variant is declared here"});
                                }
                                return RecordStop(*unit->m_Source, std::move(d));
                            }
                            if (field.m_Type.m_Name == "void")
                            {
                                return FailNonThrowing(*unit->m_Source, "E0102",
                                                       "enum payload fields cannot have type void", field.m_Span);
                            }
                        }
                    }
                    return CheckWraps(*unit->m_Source, enumeration);
                });
        }
    }
}

} // namespace Agni
