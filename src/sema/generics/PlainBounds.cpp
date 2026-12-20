#include "sema/generics/PlainBounds.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/CheckedShape.hpp"
#include "ir/DataLayout.hpp"
#include "ir/RecordLayout.hpp"
#include "ir/TypeShape.hpp"
#include "language/Capabilities.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/types/Facts.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

auto LocateDeclSpan(const Program& program, const std::string& module, Span span) -> std::string
{
    if (span.m_Start >= span.m_End)
    {
        return {};
    }
    for (const auto& unit : program.m_Units)
    {
        if (unit && unit->m_Module.m_Name == module && span.m_End <= unit->m_Source->m_Text.size())
        {
            const Location k_Loc = unit->m_Source->Locate(span);
            return k_Loc.m_File + ":" + std::to_string(k_Loc.m_Start.first) + ":" +
                   std::to_string(k_Loc.m_Start.second);
        }
    }
    return {};
}

// H2.3b (spec section 15 Raw memory rule 7, D672): whether every bit pattern of
// `t` is a valid value. Plain = integers, floats, sized arrays of Plain,
// structs (incl. instances) of all-Plain fields with no padding bytes and no
// destructor; a type parameter is Plain when bounded `T: Plain`. Not Plain:
// bool, char, enums, pointers, references, owners, optionals, results, views,
// void. Inferred from the layout the interface already carries (D673). Explain
// why `t` is not Plain for E0832 (D-C99, editors show it on hover); valid
// subtrees short-circuit in O(1) via TypeCapabilities().
auto PlainRule(const Program& program, const Type& t, std::set<std::string>& open, std::string* why) -> bool
{
    if (TypeCapabilities(program, t).m_Plain)
    {
        return true;
    }
    // Reason text is built only when asked.
    const auto k_Fail = [&](auto&& reason)
    {
        if (why)
        {
            *why = reason();
        }
        return false;
    };
    const auto k_Shown = [&]
    {
        return "`" + DisplayDiagnosticType(program, t) + "`";
    };
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
        if (const auto* q = ProjectionParts(t) ? ScopeTypeParameter(program, t) : nullptr; q && q->m_PlainBound)
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return k_Shown() + " has no `" + DisplayDiagnosticType(program, t) + ": Plain` bound";
            });
    case Type::Form::Array:
    {
        if (t.m_Length == Type::k_Unsized)
        {
            return k_Fail(
                [&]
                {
                    return "an unsized array view";
                });
        }
        std::string inner;
        if (PlainRule(program, *t.m_Element, open, why ? &inner : nullptr))
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return "its element " + inner;
            });
    }
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a pointer (not every address is valid)";
            });
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a reference";
            });
    case Type::Form::Interface:
        // R4d d1: only ever behind a reference, never a value of its own.
        return k_Fail(
            [&]
            {
                return k_Shown() + " is an interface";
            });
    case Type::Form::FnPointer:
        // R4d d2: not every address is a function (as for raw pointers).
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a function pointer";
            });
    case Type::Form::Owner:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is an owner";
            });
    case Type::Form::Optional:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is an optional (its tag has invalid bit patterns)";
            });
    case Type::Form::Result:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a result";
            });
    case Type::Form::Tuple:
        return k_Fail(
            [&]
            {
                return k_Shown() + " is unresolved";
            });
    case Type::Form::Named:
        break;
    }
    if (t.Integer() || t.Floating())
    {
        return true;
    }
    if (t.Simd())
    {
        // H7.3 (D-H7.2): Plain iff no tail padding (`Simd<f32, 3>` is 16 bytes, 12
        // of data).
        if (SimdLayout(t).m_Size * 8 == t.m_Length * static_cast<uint64_t>(t.m_Element->Bits()))
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return k_Shown() + " has tail padding (" + std::to_string(t.m_Length) + " lanes in " +
                       std::to_string(SimdLayout(t).m_Size) + " bytes)";
            });
    }
    const std::string k_Name = t.m_Name.Str();
    if (k_Name == "bool")
    {
        return k_Fail(
            [&]
            {
                return "`bool` has only 2 valid bit patterns";
            });
    }
    if (k_Name == "char")
    {
        return k_Fail(
            [&]
            {
                return "`char` bit patterns above 0x10FFFF or in the surrogate range are "
                       "invalid";
            });
    }
    if (k_Name == "void")
    {
        return k_Fail(
            [&]
            {
                return "`void` has no bytes";
            });
    }
    // D680: a never-dropped `Uninit<T>` holds poison until assume_init: never
    // Plain, so safe bitcast / bytes_of cannot read it.
    if (t.m_Traits && t.m_Traits->m_NeverDrops)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " may hold uninitialized bytes until assume_init";
            });
    }
    if (t.m_Traits && t.m_Traits->m_Parametric)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " depends on a type parameter (only concrete instances can be "
                                   "Plain)";
            });
    }
    if (!program.m_Structures || program.m_Structures->find(k_Name) == program.m_Structures->end())
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " is not a struct of Plain fields (enums, views and interfaces "
                                   "have "
                                   "invalid bit patterns)";
            });
    }
    const auto& structure = *program.m_Structures->find(k_Name)->second;
    const auto* root = structure.m_InstanceOf ? structure.m_InstanceOf : &structure;
    if (root->m_NotCopy)
    {
        return k_Fail(
            [&]
            {
                const std::string k_At = LocateDeclSpan(program, root->m_ModuleName, root->m_NotCopySpan);
                return k_Shown() + " opted out of Copy" + (k_At.empty() ? std::string() : " at " + k_At);
            });
    }
    if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedPlain)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a public type without `impl Plain`";
            });
    }
    if (structure.m_Destructor)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " has a destructor";
            });
    }
    if (structure.m_CUnion)
    {
        // H3.1b3: bytes past the written member are undefined (no padding-free
        // proof).
        return k_Fail(
            [&]
            {
                return k_Shown() + " is a c union (members overlap)";
            });
    }
    if (!open.insert(k_Name).second)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " contains itself by value";
            });
    }
    Lowering::IrTypes types;
    uint64_t packed = 0;
    std::vector<uint64_t> sizes;
    for (const auto& field : structure.m_Fields)
    {
        const auto k_Named = [&]
        {
            return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`";
        };
        std::set<std::string> layoutOpen;
        const auto k_Laid = CheckedIrShape(types, program, field.m_Type, layoutOpen);
        std::string inner;
        if (!PlainRule(program, field.m_Type, open, why ? &inner : nullptr))
        {
            open.erase(k_Name);
            return k_Fail(
                [&]
                {
                    return k_Named() + (inner.empty() ? std::string(" is not Plain") : ": " + inner);
                });
        }
        if (!k_Laid)
        {
            open.erase(k_Name);
            return k_Fail(
                [&]
                {
                    return k_Named() + " has no layout here";
                });
        }
        sizes.push_back(types.alloc_size(*k_Laid));
        packed += sizes.back();
    }
    open.erase(k_Name);
    std::set<std::string> layoutOpen;
    const auto k_Whole = CheckedIrShape(types, program, t, layoutOpen);
    if (!k_Whole)
    {
        return k_Fail(
            [&]
            {
                return k_Shown() + " has no layout here";
            });
    }
    // Padding: all-Plain fields have none inside, so any gap shows as a larger
    // struct size.
    const uint64_t k_Size = types.alloc_size(*k_Whole);
    if (Layout::HasBitfields(structure))
    {
        // H3.3a: a bitfield record is Plain when its fields cover every bit.
        uint64_t bits = 0;
        for (size_t i = 0; i < structure.m_Fields.size(); ++i)
        {
            const auto k_Width = Layout::BitWidth(structure.m_Fields[i]);
            bits += k_Width != 0 ? k_Width : sizes[i] * 8;
        }
        if (bits == k_Size * 8)
        {
            return true;
        }
        return k_Fail(
            [&]
            {
                return std::to_string(k_Size * 8 - bits) + " padding bits (bitfield record)";
            });
    }
    if (k_Size == packed)
    {
        return true;
    }
    if (!why)
    {
        return false;
    }
    // Walk the fields in offset order; the first gap is the reported one.
    std::vector<std::pair<uint64_t, size_t>> placed;
    placed.reserve(structure.m_Fields.size());
    for (size_t i = 0; i < structure.m_Fields.size(); ++i)
    {
        const auto k_FieldOffset = Lowering::FieldOffset(types, *k_Whole, {i});
        if (!k_FieldOffset)
        {
            std::fprintf(stderr, "internal error: %.*s\n", static_cast<int>(types.error().size()),
                         types.error().data());
            std::fflush(stderr);
            std::abort();
        }
        placed.emplace_back(*k_FieldOffset, i);
    }
    std::sort(placed.begin(), placed.end());
    uint64_t end = 0;
    for (const auto& [k_Offset, k_Index] : placed)
    {
        if (k_Offset > end)
        {
            return k_Fail(
                [&]
                {
                    return "padding at offset " + std::to_string(end) + " (" + std::to_string(k_Offset - end) +
                           " bytes before field `" + structure.m_Fields[k_Index].m_Name + "`)";
                });
        }
        end = std::max(end, k_Offset + sizes[k_Index]);
    }
    return k_Fail(
        [&]
        {
            return "padding at offset " + std::to_string(end) + " (" + std::to_string(k_Size - end) +
                   " trailing bytes)";
        });
}
auto PlainType(const Program& program, const Type& t) -> bool
{
    return TypeCapabilities(program, t).m_Plain;
}
// c-raw-mem-ed3 (D-C99): why `t` is not Plain, for the E0832 message; empty
// when it is Plain.
auto PlainFailure(const Program& program, const Type& t) -> std::string
{
    if (TypeCapabilities(program, t).m_Plain)
    {
        return {};
    }
    std::set<std::string> open;
    std::string why;
    PlainRule(program, t, open, &why);
    return why;
}
// The E0832 tail: ": <reason>" or nothing.
auto PlainFailureTail(const Program& program, const Type& t) -> std::string
{
    const std::string k_Reason = PlainFailure(program, t);
    return k_Reason.empty() ? std::string() : ": " + k_Reason;
}
// RF1.g (Rhift F-010, D-C370): `memory::c_zeroed<T>()` needs only "all-zero
// bytes are a valid T", not Plain: padding is allowed (nothing reads it), so
// are nullable pointers / fn pointers (zero = null), `c enum`s (open: any repr
// value), bool / char (zero = false / U+0000) and c unions of such members.
// Non-null pointers, references, owners, native enums, views and destructors
// are not. Returns the first failing reason, empty when zero-valid.
auto ZeroValidFailure(const Program& program, const Type& t, std::set<std::string>& open) -> std::string
{
    if (TypeCapabilities(program, t).m_ZeroValid)
    {
        return {};
    }
    const auto k_Shown = [&]
    {
        return "`" + DisplayDiagnosticType(program, t) + "`";
    };
    switch (t.m_Form)
    {
    case Type::Form::Array:
        if (t.m_Length == Type::k_Unsized)
        {
            return "an unsized array view";
        }
        if (const auto k_Inner = ZeroValidFailure(program, *t.m_Element, open); !k_Inner.empty())
        {
            return "its element " + k_Inner;
        }
        return {};
    case Type::Form::Optional:
        if (t.NullNiche())
        {
            return {}; // `T*?` / `(extern C fn ..)?`: zero = None
        }
        return k_Shown() + " is an optional (its tag has invalid bit patterns)";
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::FnPointer:
        return k_Shown() + " is non-null (zero is not a valid value; use `" + DisplayDiagnosticType(program, t) + "?`)";
    case Type::Form::Named:
        break;
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
    case Type::Form::Owner:
    case Type::Form::Result:
    case Type::Form::Parameter:
    case Type::Form::Interface:
    case Type::Form::Tuple:
        return k_Shown() + " has no all-zero value";
    }
    if (t.Integer() || t.Floating() || t.Simd())
    {
        return {};
    }
    const std::string k_Name = t.m_Name.Str();
    if (k_Name == "bool" || k_Name == "char")
    {
        return {};
    }
    if (t.m_Traits && (t.m_Traits->m_NeverDrops || t.m_Traits->m_Parametric))
    {
        return k_Shown() + " depends on a type parameter or holds uninitialized bytes";
    }
    if (!program.m_Structures || program.m_Structures->find(k_Name) == program.m_Structures->end())
    {
        return k_Shown() + " has no all-zero value (enums, views and interfaces have invalid "
                           "bit "
                           "patterns)";
    }
    const auto& structure = *program.m_Structures->find(k_Name)->second;
    if (structure.m_CEnum)
    {
        return {};
    }
    if (structure.m_Destructor)
    {
        return k_Shown() + " has a destructor";
    }
    if (!open.insert(k_Name).second)
    {
        return k_Shown() + " contains itself by value";
    }
    for (const auto& field : structure.m_Fields)
    {
        if (const auto k_Inner = ZeroValidFailure(program, field.m_Type, open); !k_Inner.empty())
        {
            open.erase(k_Name);
            return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + k_Inner;
        }
    }
    open.erase(k_Name);
    return {};
}

} // namespace Agni
