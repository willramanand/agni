#include "sema/types/LayoutQueries.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeShape.hpp"
#include "language/BuiltinRoles.hpp"
#include "model/Ast.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/Visibility.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// H3.1b3: whether `t` names a `c union` (member access unsafe, E0612).
auto CUnionType(const Program& program, const Type& t) -> bool
{
    if (t.m_Form != Type::Form::Named || !program.m_Structures)
    {
        return false;
    }
    const auto k_Found = program.m_Structures->find(t.m_Name.Str());
    return k_Found != program.m_Structures->end() && k_Found->second->m_CUnion;
}
// H3.2a: the record `t` names when it is `@layout::packed[(N)]`, else null.
auto PackedRecord(const Program& program, const Type& t) -> const Structure*
{
    if (t.m_Form != Type::Form::Named || !program.m_Structures)
    {
        return nullptr;
    }
    const auto k_Found = program.m_Structures->find(t.m_Name.Str());
    return k_Found != program.m_Structures->end() && !k_Found->second->m_CUnion &&
                   Layout::PackedCap(k_Found->second->m_Annotations) != 0
               ? k_Found->second
               : nullptr;
}
// Builtin type arguments must be types. A constant in a type slot is a type
// mismatch even when the count is right. Check value arity here only for calls
// that validate both lists at the same point.
auto BuiltinArgumentError(const Expr& call, size_t types, std::optional<size_t> values) -> const char*
{
    const auto k_Count = call.m_TypeArgs ? call.m_TypeArgs->size() : 0;
    if (k_Count != types || (values && call.m_Args.size() != *values))
    {
        return "E0127";
    }
    if (call.m_TypeArgs)
    {
        for (const auto& argument : *call.m_TypeArgs)
        {
            if (argument.m_Value)
            {
                return "E0102";
            }
        }
    }
    return nullptr;
}

auto ModuleShadowsName(const Unit& unit, std::string_view name) -> bool
{
    if (FindImportedSymbol(unit, std::string(name)))
    {
        return true;
    }
    const auto& m = unit.m_Module;
    const auto k_Has = [&](const auto& items)
    {
        return std::ranges::any_of(items,
                                   [&](const auto& item)
                                   {
                                       return item.m_Name == name;
                                   });
    };
    return k_Has(m.m_Functions) || k_Has(m.m_Constants) || k_Has(m.m_Globals) || k_Has(m.m_Structures) ||
           k_Has(m.m_Enumerations) || k_Has(m.m_Aliases) || k_Has(m.m_Interfaces);
}

// D671: `size_of` / `align_of` / `offset_of` named by a call
// (explicit/qualified or auto-loaded
// `$size_of` when not shadowed), else empty.
auto LayoutQueryName(Program& program, Unit& unit, const Expr& e) -> std::optional<std::string>
{
    if (e.m_Kind != Expr::Kind::Call)
    {
        return std::nullopt;
    }
    auto selected = FindModuleMember(program, unit, e.m_Text);
    if (!selected && (e.m_Text == "size_of" || e.m_Text == "align_of" || e.m_Text == "offset_of") &&
        !ModuleShadowsName(unit, e.m_Text))
    {
        selected = FindModuleMember(program, unit, "$" + e.m_Text);
    }
    if (!selected)
    {
        return std::nullopt;
    }
    const auto& name = selected->second;
    if ((name != "size_of" && name != "align_of" && name != "offset_of") ||
        program.BuiltinFamily(*selected->first, name) != BuiltinFamily::Memory)
    {
        return std::nullopt;
    }
    return name;
}
// `memory::offset_of<T>(.field.path)` (spec section 13, D669): the byte offset
// of a nested struct field from the shared layout walker (FieldOffset). The
// path is field names only, through by-value structs (generic instances too): a
// step into a reference, pointer, view, enum, array or scalar, an unknown field
// or a non-path operand is E0834; a private field is E0111 like `x.f`; a type
// not laid out here (a generic `T`) is E0834.
auto OffsetPath(const Program& program, const Unit& unit, const Type& root, const Expr& call) -> uint64_t
{
    Source* sourcePtr = ActiveUnitSource(unit);
    if (!sourcePtr)
    {
        return 0;
    }
    auto& source = *sourcePtr;
    if (call.m_Args.size() != 1)
    {
        RecordThreadStop(source, "E0834", "memory::offset_of<T>(.field.path) takes one field path", call.m_Span);
        return 0;
    }
    std::vector<std::pair<std::string, Span>> path;
    const Expr* step = call.m_Args[0].Get();
    while (step->m_Kind == Expr::Kind::Member)
    {
        path.emplace_back(step->m_Text, step->m_Span);
        step = step->m_Args[0].Get();
    }
    if (step->m_Kind != Expr::Kind::Variant || !step->m_Text.starts_with('.') || !step->m_Args.empty() ||
        step->m_Parenthesized)
    {
        RecordThreadStop(source, "E0834", "offset_of needs a field path `.field.path`", call.m_Args[0]->m_Span);
        return 0;
    }
    path.emplace_back(step->m_Text.substr(1), step->m_Span);
    std::reverse(path.begin(), path.end());
    Type at = root;
    std::vector<size_t> indices;
    std::vector<Type> parents; // the record type each path step indexes
    for (const auto& [k_Name, k_Span] : path)
    {
        const auto k_Found =
            at.m_Form == Type::Form::Named ? program.m_Structures->find(at.m_Name) : program.m_Structures->end();
        if (k_Found == program.m_Structures->end())
        {
            RecordThreadStop(source, "E0834",
                             "offset_of path steps into `" + DisplayDiagnosticType(program, at) +
                                 "`, which is not a struct; the path never goes "
                                 "through references, "
                                 "pointers, views, enums or arrays",
                             k_Span);
            return 0;
        }
        const auto& structure = *k_Found->second;
        const auto& fields = structure.m_Fields;
        const auto k_Field = std::find_if(fields.begin(), fields.end(),
                                          [&](const Field& f)
                                          {
                                              return f.m_Name == k_Name;
                                          });
        if (k_Field == fields.end())
        {
            RecordThreadStop(source, "E0834",
                             "offset_of path: unknown field '" + k_Name + "' on " + DisplayDiagnosticType(program, at),
                             k_Span);
            return 0;
        }
        if (structure.m_ModuleName != unit.m_Module.m_Name &&
            (!structure.m_PublicSymbol || !k_Field->m_PublicSymbol ||
             PackageHidden(program, unit, *k_Field, structure.m_ModuleName)))
        {
            RecordThreadStop(source, "E0111", "field '" + k_Name + "' is private to module " + structure.m_ModuleName,
                             k_Span);
            return 0;
        }
        if (Layout::BitWidth(*k_Field) != 0)
        {
            RecordThreadStop(source, "E0834",
                             "offset_of path names bitfield '" + k_Name + "', which has no byte offset of its own",
                             k_Span);
            return 0;
        }
        indices.push_back(static_cast<size_t>(k_Field - fields.begin()));
        parents.push_back(at);
        at = k_Field->m_Type;
    }
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, program, root, open);
    if (!k_Laid)
    {
        RecordThreadStop(source, "E0834",
                         "offset_of needs a laid-out struct; `" + DisplayDiagnosticType(program, root) +
                             "` is not one here (a generic parameter answers per "
                             "instance only for "
                             "size_of / align_of)",
                         call.m_Span);
        return 0;
    }
    // H3.3a: a bitfield record's bytes are opaque to FieldOffset; the engine
    // places its fields.
    const auto k_BitfieldRecord = [&](const Type& t) -> const Structure*
    {
        const auto k_Found = program.m_Structures->find(t.m_Name);
        return k_Found != program.m_Structures->end() && !k_Found->second->m_CUnion &&
                       Layout::HasBitfields(*k_Found->second)
                   ? k_Found->second
                   : nullptr;
    };
    if (std::none_of(parents.begin(), parents.end(),
                     [&](const Type& t)
                     {
                         return CUnionType(program, t) || k_BitfieldRecord(t);
                     }))
    {
        const auto k_FieldOffset = Lowering::FieldOffset(types, *k_Laid, indices);
        if (!k_FieldOffset)
        {
            std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.Error().size()),
                         types.Error().data());
            std::fflush(stderr);
            std::abort();
        }
        return *k_FieldOffset;
    }
    // H3.1b3: a `c union` member sits at offset 0; the other steps add their
    // struct offset.
    uint64_t offset = 0;
    for (size_t i = 0; i < parents.size(); ++i)
    {
        if (CUnionType(program, parents[i]))
        {
            continue;
        }
        if (const auto* record = k_BitfieldRecord(parents[i]))
        {
            std::vector<StorageLayout> own;
            own.reserve(record->m_Fields.size());
            for (const auto& member : record->m_Fields)
            {
                std::set<std::string> memberOpen;
                const auto k_Shape = CheckedIrShape(types, program, member.m_Type, memberOpen);
                if (!k_Shape)
                {
                    std::fprintf(stderr, "internal error: missing IR shape for field layout\n");
                    std::fflush(stderr);
                    std::abort();
                }
                own.push_back(Layout::FieldLayout({types.AllocSize(*k_Shape), types.Alignment(*k_Shape)}, *record,
                                                  member, *program.m_Target));
            }
            offset += Layout::CStructPlaces(*record, own, *program.m_Target).m_Fields[indices[i]].m_ByteOffset;
            continue;
        }
        std::set<std::string> stepOpen;
        const auto k_Parent = CheckedIrShape(types, program, parents[i], stepOpen);
        if (!k_Parent)
        {
            std::fprintf(stderr, "internal error: missing IR shape for parent layout\n");
            std::fflush(stderr);
            std::abort();
        }
        const auto k_StepOffset = Lowering::FieldOffset(types, *k_Parent, {indices[i]});
        if (!k_StepOffset)
        {
            std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.Error().size()),
                         types.Error().data());
            std::fflush(stderr);
            std::abort();
        }
        offset += *k_StepOffset;
    }
    return offset;
}
auto MemoryLayoutQuery(std::string_view name) -> bool
{
    return name == "size_of" || name == "align_of" || name == "offset_of";
}

} // namespace Agni
