#include "ir/Reflection.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>

#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeShape.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "Target.hpp"

namespace Agni
{

auto ReflectTypeName(const Type& t) -> std::string
{
    const std::string k_Shown = DisplayType(t);
    std::string out;
    out.reserve(k_Shown.size());
    for (size_t i = 0; i < k_Shown.size(); ++i)
    {
        if (k_Shown[i] == '.' && i > 0 && i + 1 < k_Shown.size() &&
            (std::isalnum(static_cast<unsigned char>(k_Shown[i - 1])) || k_Shown[i - 1] == '_') &&
            (std::isalnum(static_cast<unsigned char>(k_Shown[i + 1])) || k_Shown[i + 1] == '_'))
        {
            out += "::";
        }
        else
        {
            out += k_Shown[i];
        }
    }
    return out;
}

// L-7 slice 1 (D1052, D1053): std::reflect's closed FieldKind code of `t`
// (FieldKind order in stdlib/std/reflect.agni); isize / usize are the
// fixed-width kind of the target pointer width.
auto ReflectKind(const Program& program, const Type& t) -> uint32_t
{
    if (t.m_Form == Type::Form::Array)
    {
        return 13;
    }
    if (t.Pointer() || t.CFnPointer() || t.Reference())
    {
        return 14;
    }
    if (t.m_Form != Type::Form::Named)
    {
        return 15;
    }
    const bool k_Wide = !program.m_Target || program.m_Target->m_PointerBits == 64;
    static const std::map<std::string, uint32_t, std::less<>> k_Scalars = {
        {"bool", 0}, {"i8", 1},  {"i16", 2}, {"i32", 3}, {"i64", 4},  {"u8", 5},
        {"u16", 6},  {"u32", 7}, {"u64", 8}, {"f32", 9}, {"f64", 10}, {"c_char", 1},
    };
    if (const auto k_Found = k_Scalars.find(t.m_Name); k_Found != k_Scalars.end())
    {
        return k_Found->second;
    }
    if (t.m_Name == "isize")
    {
        return k_Wide ? 4 : 3;
    }
    if (t.m_Name == "usize")
    {
        return k_Wide ? 8 : 7;
    }
    if (program.m_Structures->contains(t.m_Name))
    {
        return 11;
    }
    if (program.m_Enumerations->contains(t.m_Name))
    {
        return 12;
    }
    return 15;
}
// L-7 slice 1 (D1053): the runtime descriptor of `reflect struct` `t` as static
// text walked by std::reflect: `name NUL size NUL align NUL`, then per `pub`
// field `name NUL offset NUL size NUL kind NUL optional NUL link NUL` (decimal
// numbers, FieldKind codes; optional = 1 for an `X?` field; link = its
// `@link::name` or empty). Private fields are absent (spec 13). Else nullopt
// with the E0102 reason in `why`.
auto ReflectDescriptor(const Program& program, const Type& t, std::string& why) -> std::optional<std::string>
{
    const auto k_Found =
        t.m_Form == Type::Form::Named ? program.m_Structures->find(t.m_Name) : program.m_Structures->end();
    if (k_Found == program.m_Structures->end() || !k_Found->second->m_Reflect)
    {
        why = DisplayDiagnosticType(program, t) + " is not a reflect struct; declare `reflect struct`";
        return std::nullopt;
    }
    const Structure& structure = *k_Found->second;
    if (structure.m_CUnion || Layout::HasBitfields(structure))
    {
        why = "reflect struct " + DisplayDiagnosticType(program, t) +
              " has no byte offset per field (a `c union` or bitfields); v1 "
              "reflects plain fields";
        return std::nullopt;
    }
    Lowering::IrTypes types;
    std::set<std::string> open;
    const auto k_Laid = CheckedIrShape(types, program, t, open);
    if (!k_Laid)
    {
        why = "reflect struct " + DisplayDiagnosticType(program, t) + " has no layout here";
        return std::nullopt;
    }
    const uint64_t k_TotalSize = types.AllocSize(*k_Laid);
    const uint64_t k_TotalAlign = types.Alignment(*k_Laid);
    if (types.HasError())
    {
        why = std::string(types.Error());
        return std::nullopt;
    }
    std::string text = structure.m_Name;
    text += '\0';
    text += std::to_string(k_TotalSize) + '\0';
    text += std::to_string(k_TotalAlign) + '\0';
    for (size_t i = 0; i < structure.m_Fields.size(); ++i)
    {
        const Field& field = structure.m_Fields[i];
        if (!field.m_PublicSymbol)
        {
            continue;
        }
        std::set<std::string> fieldOpen;
        const auto k_Shape = CheckedIrShape(types, program, field.m_Type, fieldOpen);
        text += field.m_Name + '\0';
        const auto k_FieldOffset = Lowering::FieldOffset(types, *k_Laid, {i});
        if (!k_FieldOffset)
        {
            why = std::string(types.Error());
            return std::nullopt;
        }
        const uint64_t k_FieldSize = k_Shape ? types.AllocSize(*k_Shape) : 0;
        if (types.HasError())
        {
            why = std::string(types.Error());
            return std::nullopt;
        }
        if (k_Shape)
        {
            const uint64_t k_FieldAlign = types.Alignment(*k_Shape);
            if (types.HasError())
            {
                why = std::string(types.Error());
                return std::nullopt;
            }
            const TargetDescription& target = program.m_Target ? *program.m_Target : HostTarget();
            const uint64_t k_PlaceAlign = Layout::FieldAlignment(k_FieldAlign, structure, field, target);
            if (k_PlaceAlign < k_FieldAlign || (k_FieldAlign > 1 && (*k_FieldOffset % k_FieldAlign) != 0))
            {
                why = "reflect struct " + DisplayDiagnosticType(program, t) + " has unaligned field `" + field.m_Name +
                      "`; v1 reflects naturally aligned fields";
                return std::nullopt;
            }
        }
        text += std::to_string(*k_FieldOffset) + '\0';
        text += std::to_string(k_FieldSize) + '\0';
        text += std::to_string(ReflectKind(program, field.m_Type)) + '\0';
        // L-7 slice 2: `1` when the field is an optional `X?`, then its
        // `@link::name` text (empty without one), for std::dylib's symbol tables.
        text += field.m_Type.m_Form == Type::Form::Optional ? "1" : "0";
        text += '\0';
        for (const auto& a : field.m_Annotations)
        {
            if (a.m_Space == "link" && a.m_Name == "name" && a.m_Text)
            {
                // L-7 s2 review: the text sits between NULs, so a NUL (or any
                // non-C-identifier) would shift std::reflect's walk; a link name is a C
                // symbol anyway.
                const std::string& sym = *a.m_Text;
                const bool k_Identifier = !sym.empty() && !std::isdigit(static_cast<unsigned char>(sym[0])) &&
                                          std::ranges::all_of(sym,
                                                              [](char c)
                                                              {
                                                                  const auto k_U = static_cast<unsigned char>(c);
                                                                  return k_U < 0x80 && (std::isalnum(k_U) || c == '_');
                                                              });
                if (!k_Identifier)
                {
                    why = "field `" + field.m_Name + "` of reflect struct " + DisplayDiagnosticType(program, t) +
                          " has `@link::name` text that is not a plain ASCII C identifier";
                    return std::nullopt;
                }
                text += sym;
            }
        }
        text += '\0';
    }
    return text;
}

} // namespace Agni
