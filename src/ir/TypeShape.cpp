#include "ir/TypeShape.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ir/Builder.hpp"
#include "ir/RecordLayout.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni::Lowering
{

auto IrShape(IrTypes& types, const Type& t, const NamedShape& named, bool sizedOnly) -> std::optional<IrType>
{
    const auto k_Part = [&](const Type& inner)
    {
        return IrShape(types, inner, named, sizedOnly);
    };
    if (t.m_Form == Type::Form::Result)
    {
        std::vector<IrType> value;
        if (t.m_Element->m_Name != "void")
        {
            auto ok = k_Part(*t.m_Element);
            if (!ok)
            {
                return std::nullopt;
            }
            value.push_back(*ok);
        }
        auto error = k_Part(*t.m_Error);
        if (!error)
        {
            return std::nullopt;
        }
        return types.Literal({types.I32(), types.Literal(value, false), types.Literal({*error}, false)}, true);
    }
    if (t.Slice())
    {
        return types.SliceType();
    }
    if (t.InterfaceReference() ||
        (t.m_Form == Type::Form::Owner && t.m_Element && t.m_Element->m_Form == Type::Form::Interface))
    {
        return types.FatPtrType(); // R4d d1: {data, vtable}
    }
    // H4.2c (D889): `T*?` is one pointer word, None = null (Type::null_niche).
    if (t.Reference() || t.m_Form == Type::Form::Owner || t.Pointer() || t.FnPointer() || t.NullNiche())
    {
        return types.Ptr();
    }
    if (t.m_Form == Type::Form::Array || t.m_Form == Type::Form::Optional)
    {
        if (t.m_Form == Type::Form::Array && sizedOnly && t.m_Length == Type::k_Unsized)
        {
            return std::nullopt;
        }
        auto element = k_Part(*t.m_Element);
        if (!element)
        {
            return std::nullopt;
        }
        return t.m_Form == Type::Form::Array ? types.Array(t.m_Length, *element)
                                             : types.Literal({types.I1(), *element}, true);
    }
    if (t.m_Form != Type::Form::Named)
    {
        return std::nullopt;
    }
    // f32 / f64 report bits() too, so the floats go first; bits() runs once.
    if (t.m_Name == "f32")
    {
        return types.F32();
    }
    if (t.m_Name == "f64")
    {
        return types.F64();
    }
    if (t.m_Name == "f16")
    {
        return types.F16();
    }
    if (t.m_Name == "bf16")
    {
        return types.Bf16();
    }
    if (const int k_Bits = t.Bits())
    {
        return types.Integer(static_cast<unsigned>(k_Bits));
    }
    if (t.Simd())
    {
        if (const auto k_Element = k_Part(*t.m_Element))
        {
            return types.Vector(t.m_Length, *k_Element); // H7.3: `<N x T>`
        }
        return std::nullopt;
    }
    return named(t);
}
namespace
{
// H3.1b3 (D701): `c union` body (ir/type_shape.h NamedBody). The integer head
// carries the alignment (i8 .. i128 align 1 .. 16 on every target.cpp
// datalayout) and covers every byte with the tail, so a by-value copy (leaves)
// moves all bytes whichever member was written.
auto UnionBody(IrTypes& types, const Structure& structure, const NamedShape& field, std::vector<IrType>* unionMembers)
    -> std::optional<IrType>
{
    std::vector<IrType> members;
    std::vector<StorageLayout> sizes;
    members.reserve(structure.m_Fields.size());
    sizes.reserve(structure.m_Fields.size());
    for (const auto& member : structure.m_Fields)
    {
        auto value = field(member.m_Type);
        if (!value)
        {
            return std::nullopt;
        }
        const uint64_t k_MemberSize = types.AllocSize(*value);
        const uint64_t k_MemberAlign = types.Alignment(*value);
        if (types.HasError())
        {
            return std::nullopt;
        }
        members.push_back(*value);
        sizes.push_back(
            Layout::FieldAligned({k_MemberSize, k_MemberAlign}, Layout::RecordAlignment(member.m_Annotations)));
    }
    const auto k_Whole = Layout::Aligned(Layout::UnionOf(sizes), Layout::RecordAlignment(structure.m_Annotations));
    std::vector<IrType> fields;
    if (k_Whole.m_Size > 0)
    {
        const uint64_t k_Head = std::min<uint64_t>(k_Whole.m_Align, 16);
        fields.push_back(types.Integer(static_cast<unsigned>(k_Head * 8)));
        if (k_Whole.m_Size > k_Head)
        {
            fields.push_back(types.Array(k_Whole.m_Size - k_Head, types.I8()));
        }
    }
    if (k_Whole.m_Align > (fields.empty() ? 1 : 16))
    {
        fields.push_back(types.AlignMarker(k_Whole.m_Align));
    }
    if (unionMembers)
    {
        *unionMembers = std::move(members);
    }
    return types.Literal(fields, false);
}
} // namespace
auto NamedBody(IrTypes& types, const Program& program, std::string_view name, const NamedShape& field,
               std::vector<IrType>* unionMembers) -> std::optional<IrType>
{
    const std::string k_Key(name);
    const auto k_FieldsOf = [&](const auto& list, std::vector<IrType>& out)
    {
        out.reserve(out.size() + list.size());
        for (const auto& member : list)
        {
            auto value = field(member.m_Type);
            if (!value)
            {
                return false;
            }
            out.push_back(*value);
        }
        return true;
    };
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(k_Key); k_Found != program.m_Enumerations->end())
        {
            if (k_Found->second->m_ReprType)
            {
                return field(*k_Found->second->m_ReprType);
            }
            std::vector<IrType> fields{types.I32()};
            for (const auto& variant : k_Found->second->m_Variants)
            {
                std::vector<IrType> payload;
                if (!k_FieldsOf(variant.m_Fields, payload))
                {
                    return std::nullopt;
                }
                fields.push_back(types.Literal(payload, false));
            }
            return types.Literal(fields, true);
        }
    }
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(k_Key); k_Found != program.m_Structures->end())
        {
            if (k_Found->second->m_CUnion)
            {
                return UnionBody(types, *k_Found->second, field, unionMembers);
            }
            if (k_Found->second->m_Distinct)
            {
                return field(k_Found->second->m_Fields[0].m_Type); // H3.1c: T's own shape
            }
            if (Layout::HasBitfields(*k_Found->second))
            {
                // H3.3a slice 1: a bitfield record is its engine bytes `[size x i8]` +
                // an alignment marker (field access lands in slice 2, E0901 until
                // then).
                std::vector<StorageLayout> own;
                own.reserve(k_Found->second->m_Fields.size());
                for (const auto& member : k_Found->second->m_Fields)
                {
                    auto value = field(member.m_Type);
                    if (!value)
                    {
                        return std::nullopt;
                    }
                    const uint64_t k_MemberSize = types.AllocSize(*value);
                    const uint64_t k_MemberAlign = types.Alignment(*value);
                    if (types.HasError())
                    {
                        return std::nullopt;
                    }
                    own.push_back(Layout::FieldLayout({k_MemberSize, k_MemberAlign}, *k_Found->second, member,
                                                      *program.m_Target));
                }
                const auto k_Whole =
                    Layout::Aligned(Layout::CStructPlaces(*k_Found->second, own, *program.m_Target).m_Whole,
                                    Layout::RecordAlignment(k_Found->second->m_Annotations));
                // Integer head + byte tail like union_body, so by-value copies have
                // leaves.
                std::vector<IrType> bytes;
                const uint64_t k_Head = std::min<uint64_t>(k_Whole.m_Align, 16);
                bytes.push_back(types.Integer(static_cast<unsigned>(k_Head * 8)));
                if (k_Whole.m_Size > k_Head)
                {
                    bytes.push_back(types.Array(k_Whole.m_Size - k_Head, types.I8()));
                }
                if (k_Whole.m_Align > 16)
                {
                    bytes.push_back(types.AlignMarker(k_Whole.m_Align));
                }
                return types.Literal(bytes, false);
            }
            std::vector<IrType> fields;
            fields.reserve(k_Found->second->m_Fields.size());
            const auto k_Cap = Layout::PackedCap(k_Found->second->m_Annotations);
            for (const auto& member : k_Found->second->m_Fields)
            {
                auto value = field(member.m_Type);
                if (!value)
                {
                    return std::nullopt;
                }
                // H3.1b2: a field `@layout::align(N)` above its natural alignment puts
                // a zero-byte marker right before it, so LLVM places it at the next
                // multiple of N; IrTypes::physical maps field numbers past the markers
                // (D698).
                const auto k_Natural = types.Alignment(*value);
                if (types.HasError())
                {
                    return std::nullopt;
                }
                // H3.2b: the engine's per-target rule (src/ir/record_layout.h
                // FieldAlignment, L13).
                const auto k_Want = Layout::FieldAlignment(k_Natural, *k_Found->second, member, *program.m_Target);
                if (k_Cap != 0 && k_Natural > k_Cap)
                {
                    // H3.2a (D708): a field above the pack cap becomes a `[S x i8]`
                    // stand-in at the engine's alignment (a marker before it when > 1);
                    // LLVM's own layout then equals the engine's and field access uses
                    // the field's shape (IrTypes::set_packed).
                    if (k_Want > 1)
                    {
                        fields.push_back(types.AlignMarker(k_Want));
                    }
                    const uint64_t k_MemberSize = types.AllocSize(*value);
                    if (types.HasError())
                    {
                        return std::nullopt;
                    }
                    fields.push_back(types.Array(k_MemberSize, types.I8()));
                    continue;
                }
                if (k_Want > k_Natural)
                {
                    fields.push_back(types.AlignMarker(k_Want));
                }
                fields.push_back(*value);
            }
            // H3.1b: an alignment above the natural one ends the body with a
            // zero-byte marker (src/ir/record_layout.h); at or below it (L2) the body
            // is today's, no IR change.
            const auto k_Raise = Layout::RecordAlignment(k_Found->second->m_Annotations);
            const auto k_CurrentAlign = types.Alignment(types.Literal(fields, false));
            if (types.HasError())
            {
                return std::nullopt;
            }
            if (k_Raise > k_CurrentAlign)
            {
                fields.push_back(types.AlignMarker(k_Raise));
            }
            return types.Literal(fields, false);
        }
    }
    return std::nullopt;
}
auto FieldOffset(const IrTypes& types, IrType shape, const std::vector<size_t>& indices) -> std::optional<uint64_t>
{
    uint64_t offset = 0;
    for (const size_t k_Logical : indices)
    {
        if (!shape)
        {
            types.FailNullType();
            return std::nullopt;
        }
        const auto* body = types.Fields(shape);
        const size_t k_Index = body ? types.Physical(shape, k_Logical) : k_Logical;
        if (!body || k_Index >= body->size())
        {
            types.Fail("internal error: IR type mismatch: no field " + std::to_string(k_Index) + " in " + shape.Text());
            return std::nullopt;
        }
        uint64_t at = 0;
        for (size_t i = 0; i <= k_Index; ++i)
        {
            const uint64_t k_Align = types.Alignment((*body)[i]);
            if (types.HasError() || k_Align == 0)
            {
                return std::nullopt;
            }
            at = (at + k_Align - 1) / k_Align * k_Align;
            if (i < k_Index)
            {
                const uint64_t k_Size = types.AllocSize((*body)[i]);
                if (types.HasError())
                {
                    return std::nullopt;
                }
                at += k_Size;
            }
        }
        offset += at;
        shape = (*body)[k_Index];
    }
    return offset;
}

} // namespace Agni::Lowering
