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

namespace
{
// Builds an overlapped union payload type for tagged unions (`Result<T, E>` and
// native non-repr `enum`). When the enclosing `{ i32, payload }` fits in 16 bytes
// (Direct ABI limit), uses scalar integer words so IrTypes::Leaves() stays array-free
// and enables direct 2-register passing; above 16 bytes uses UnionBody's byte-tail layout.
auto BuildTaggedPayloadUnion(IrTypes& types, const std::vector<IrType>& payloads) -> std::optional<IrType>
{
    std::vector<StorageLayout> sizes;
    sizes.reserve(payloads.size());
    for (const auto k_Payload : payloads)
    {
        const uint64_t k_Sz = types.AllocSize(k_Payload);
        const uint64_t k_Al = types.Alignment(k_Payload);
        if (types.HasError())
        {
            return std::nullopt;
        }
        sizes.push_back({k_Sz, k_Al});
    }
    const auto k_Whole = Layout::UnionOf(sizes);
    if (k_Whole.m_Size == 0 && k_Whole.m_Align <= 1)
    {
        return IrType{};
    }
    const uint64_t k_TagEnd = Layout::AlignUp(4, k_Whole.m_Align);
    const uint64_t k_TotalAlign = std::max<uint64_t>(4, k_Whole.m_Align);
    const uint64_t k_TotalSize = Layout::AlignUp(k_TagEnd + k_Whole.m_Size, k_TotalAlign);
    std::vector<IrType> fields;
    if (k_Whole.m_Size > 0)
    {
        if (k_TotalSize <= 32 && k_Whole.m_Align <= 16)
        {
            const uint64_t k_Unit = std::max<uint64_t>(1, k_Whole.m_Align);
            const uint64_t k_Count = k_Whole.m_Size / k_Unit;
            const auto k_Word = types.Integer(static_cast<unsigned>(k_Unit * 8));
            fields.assign(static_cast<size_t>(k_Count), k_Word);
        }
        else
        {
            const uint64_t k_Head = std::min<uint64_t>(k_Whole.m_Align, 16);
            fields.push_back(types.Integer(static_cast<unsigned>(k_Head * 8)));
            if (k_Whole.m_Size > k_Head)
            {
                fields.push_back(types.Array(k_Whole.m_Size - k_Head, types.I8()));
            }
        }
    }
    if (k_Whole.m_Align > (fields.empty() ? 1 : 16))
    {
        fields.push_back(types.AlignMarker(k_Whole.m_Align));
    }
    return types.Literal(fields, false);
}
} // namespace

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
        const IrType k_OkPayload = types.Literal(value, false);
        const IrType k_ErrPayload = types.Literal({*error}, false);
        auto payloadUnion = BuildTaggedPayloadUnion(types, {k_OkPayload, k_ErrPayload});
        if (!payloadUnion)
        {
            return std::nullopt;
        }
        return types.TaggedResult(k_OkPayload, k_ErrPayload, *payloadUnion);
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
               std::vector<IrType>* unionMembers, std::vector<IrType>* variantPayloads) -> std::optional<IrType>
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
            std::vector<IrType> payloads;
            payloads.reserve(k_Found->second->m_Variants.size());
            for (const auto& variant : k_Found->second->m_Variants)
            {
                std::vector<IrType> payload;
                if (!k_FieldsOf(variant.m_Fields, payload))
                {
                    return std::nullopt;
                }
                payloads.push_back(types.Literal(payload, false));
            }
            auto payloadUnion = BuildTaggedPayloadUnion(types, payloads);
            if (!payloadUnion)
            {
                return std::nullopt;
            }
            if (variantPayloads)
            {
                *variantPayloads = std::move(payloads);
                std::vector<IrType> fields{types.I32()};
                if (*payloadUnion)
                {
                    fields.push_back(*payloadUnion);
                }
                return types.Literal(fields, true);
            }
            return types.TaggedEnum(*payloadUnion, std::move(payloads));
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
            std::vector<IrTypeNode::PackedMember> packedMembers;
            bool hasPackedStandIn = false;
            if (k_Cap != 0)
            {
                packedMembers.reserve(k_Found->second->m_Fields.size());
            }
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
                if (k_Cap != 0)
                {
                    packedMembers.push_back({*value, k_Want < k_Natural ? k_Want : 0});
                }
                if (k_Cap != 0 && k_Natural > k_Cap)
                {
                    // H3.2a (D708): a field above the pack cap becomes a `[S x i8]`
                    // stand-in at the engine's alignment (a marker before it when > 1);
                    // LLVM's own layout then equals the engine's and field access uses
                    // the field's shape (IrTypes::set_packed).
                    hasPackedStandIn = true;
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
            if (hasPackedStandIn)
            {
                return types.PackedLiteral(fields, std::move(packedMembers));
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
        const bool k_TaggedVariant = !shape->m_VariantPayloads.empty() && k_Logical >= 1;
        const size_t k_Index = k_TaggedVariant ? 1 : (body ? types.Physical(shape, k_Logical) : k_Logical);
        if (k_TaggedVariant)
        {
            const size_t k_VarIdx = k_Logical - 1;
            if (k_VarIdx >= shape->m_VariantPayloads.size())
            {
                types.Fail("internal error: IR type mismatch: no variant " + std::to_string(k_VarIdx) + " in " +
                           shape.Text());
                return std::nullopt;
            }
            if (!body || body->size() < 2)
            {
                shape = shape->m_VariantPayloads[k_VarIdx];
                continue;
            }
        }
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
        if (k_TaggedVariant)
        {
            shape = shape->m_VariantPayloads[k_Logical - 1];
        }
        else if (!shape->m_PackedMembers.empty())
        {
            if (k_Logical >= shape->m_PackedMembers.size())
            {
                types.Fail("internal error: IR type mismatch: no field " + std::to_string(k_Logical) + " in " +
                           shape.Text());
                return std::nullopt;
            }
            shape = shape->m_PackedMembers[k_Logical].m_Shape;
        }
        else
        {
            shape = (*body)[k_Index];
        }
    }
    return offset;
}

} // namespace Agni::Lowering
