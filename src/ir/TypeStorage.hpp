#pragma once

#include <algorithm>
#include <cstdint>

#include "model/ReturnMove.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni
{

namespace Layout
{
// Struct layout arithmetic, saturating just above the storage limit (no
// overflow).
inline constexpr uint64_t k_SaturatedSize = k_StorageLimit + 1;
// Returns the field's offset (--emit-layout reports it from this one rule).
inline auto AppendField(StorageLayout& record, StorageLayout field) -> uint64_t
{
    // Alignment is at least 1 for every layout; the floor keeps the division
    // total.
    const auto k_Align = std::max<uint64_t>(field.m_Align, 1);
    const auto k_Offset = (record.m_Size + k_Align - 1) / k_Align * k_Align;
    record.m_Size = std::min(k_SaturatedSize, k_Offset + field.m_Size);
    record.m_Align = std::max(record.m_Align, k_Align);
    return k_Offset;
}
inline auto FinishRecord(StorageLayout record) -> StorageLayout
{
    record.m_Size = (record.m_Size + record.m_Align - 1) / record.m_Align * record.m_Align;
    return record;
}
// Storage of a type from the storage of its parts (`part` lays out an element /
// error); `nominal` lays out a named struct or enum.
template <typename Part, typename Nominal>
auto LayoutStep(const Type& type, const Part& part, const Nominal& nominal) -> StorageLayout
{
    if (type.m_Form == Type::Form::Result)
    {
        const auto k_Ok = part(*type.m_Element);
        const auto k_Err = part(*type.m_Error);
        const uint64_t k_PayloadAlign = std::max<uint64_t>({1, k_Ok.m_Align, k_Err.m_Align});
        const uint64_t k_RawSize = std::max(k_Ok.m_Size, k_Err.m_Size);
        const uint64_t k_PayloadSize = k_RawSize <= k_SaturatedSize - (k_PayloadAlign - 1)
                                           ? (k_RawSize + k_PayloadAlign - 1) / k_PayloadAlign * k_PayloadAlign
                                           : k_SaturatedSize;
        StorageLayout out{4, 4};
        if (k_PayloadSize > 0 || k_PayloadAlign > 1)
        {
            AppendField(out, {k_PayloadSize, k_PayloadAlign});
        }
        return FinishRecord(out);
    }
    if (type.Slice() || type.InterfaceReference() || IsOwnedInterfaceType(type))
    {
        return {16, 8}; // R4d d1: an interface reference or owned interface =
                        // {data, vtable}
    }
    if (type.Reference() || type.m_Form == Type::Form::Owner || type.Pointer() || type.FnPointer() || type.NullNiche())
    {
        return {8, 8}; // H4.2c (D889): `T*?` = one pointer word, None = null
    }
    if (type.m_Form == Type::Form::Array)
    {
        if (type.m_Length == Type::k_Unsized)
        {
            return {};
        }
        const auto k_Element = part(*type.m_Element);
        const auto k_Size = k_Element.m_Size != 0 && type.m_Length > k_SaturatedSize / k_Element.m_Size
                                ? k_SaturatedSize
                                : k_Element.m_Size * type.m_Length;
        return {k_Size, k_Element.m_Align};
    }
    if (type.m_Form == Type::Form::Optional)
    {
        StorageLayout out{1, 1};
        AppendField(out, part(*type.m_Element));
        return FinishRecord(out);
    }
    if (type.m_Name == "void" || type.m_Name.Empty() || type.m_Form == Type::Form::Parameter ||
        type.m_Form == Type::Form::Interface)
    {
        // A type parameter's storage is its instance's (D115: never lowered); an
        // interface leaf exists only behind `&I` (R4d d1).
        return {};
    }
    if (const auto k_Bits = static_cast<uint64_t>(type.Bits()))
    {
        const auto k_Bytes = (k_Bits + 7) / 8;
        return {k_Bytes, k_Bytes};
    }
    if (type.Simd())
    {
        // H7.3 (D-H7.2, D903): `<N x T>` = N * size(T) rounded up to a power of
        // two, aligned to that size (x86-64 / riscv64 C ABI; aarch64's 16-byte cap
        // waits for H7.0b).
        return SimdLayout(type);
    }
    return nominal(type);
}
template <typename Nominal>
auto LayoutWith(const Type& type, const Nominal& nominal) -> StorageLayout
{
    return LayoutStep(
        type,
        [&](const Type& child)
        {
            return LayoutWith(child, nominal);
        },
        nominal);
}

} // namespace Layout

} // namespace Agni
