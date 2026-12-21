#include "ir/RecordLayout.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/StorageLayout.hpp"
#include "Target.hpp"

namespace Agni::Layout
{

auto RecordAlignment(const std::vector<BuiltinAnnotation>& annotations) -> std::uint64_t
{
    for (const auto& a : annotations)
    {
        if (a.m_Space == "layout" && a.m_Name == "align" && a.m_Number)
        {
            return *a.m_Number; // the parser proved a power of two <= 2^32, one per
                                // record (E0803)
        }
    }
    return 0;
}

auto Aligned(StorageLayout natural, std::uint64_t alignment) -> StorageLayout
{
    if (alignment <= natural.m_Align)
    {
        return natural; // L2: never lowers
    }
    natural.m_Align = alignment;
    // A saturated size (over the storage limit, refused by the caller) stays
    // saturated.
    if (natural.m_Size <= std::numeric_limits<std::uint64_t>::max() - (alignment - 1))
    {
        natural.m_Size = (natural.m_Size + alignment - 1) / alignment * alignment;
    }
    return natural;
}

auto FieldAligned(StorageLayout natural, std::uint64_t alignment) -> StorageLayout
{
    natural.m_Align = std::max(natural.m_Align, alignment);
    return natural;
}

auto PackedCap(const std::vector<BuiltinAnnotation>& annotations) -> std::uint64_t
{
    for (const auto& a : annotations)
    {
        if (a.m_Space == "layout" && a.m_Name == "packed")
        {
            return a.m_Number ? *a.m_Number : 1; // power of two (parser / const fold), one per record
        }
    }
    return 0;
}

auto FieldAlignment(std::uint64_t natural, const Structure& record, const Field& field, const TargetDescription& target)
    -> std::uint64_t
{
    const auto k_Raise = RecordAlignment(field.m_Annotations);
    const auto k_Cap = record.m_CUnion ? 0 : PackedCap(record.m_Annotations);
    if (k_Cap == 0)
    {
        return std::max(natural, k_Raise);
    }
    const bool k_Pragma = std::any_of(record.m_Annotations.begin(), record.m_Annotations.end(),
                                      [](const auto& a)
                                      {
                                          return a.m_Space == "layout" && a.m_Name == "packed" && a.m_Number;
                                      });
    if (record.m_CLayout && k_Pragma && std::string_view{target.m_Abi} != "msvc")
    {
        return std::min(std::max(natural, k_Raise),
                        k_Cap); // Itanium: the pack caps the raise (L13)
    }
    return std::max(std::min(natural, k_Cap), k_Raise);
}

auto FieldLayout(StorageLayout natural, const Structure& record, const Field& field, const TargetDescription& target)
    -> StorageLayout
{
    natural.m_Align = FieldAlignment(natural.m_Align, record, field, target);
    return natural;
}

auto UnionOf(const std::vector<StorageLayout>& members) -> StorageLayout
{
    StorageLayout out{0, 1};
    for (const auto& member : members)
    {
        out.m_Size = std::max(out.m_Size, member.m_Size);
        out.m_Align = std::max(out.m_Align, member.m_Align);
    }
    return Aligned({out.m_Size, 1}, out.m_Align);
}

auto BitWidth(const Field& field) -> std::uint64_t
{
    for (const auto& a : field.m_Annotations)
    {
        if (a.m_Space == "layout" && a.m_Name == "bits" && a.m_Number)
        {
            return *a.m_Number; // checker proved 1..width (E0842)
        }
    }
    return 0;
}

auto HasBitfields(const Structure& record) -> bool
{
    return std::any_of(record.m_Fields.begin(), record.m_Fields.end(),
                       [](const Field& f)
                       {
                           return BitWidth(f) != 0;
                       });
}

auto AlignUp(std::uint64_t value, std::uint64_t align) -> std::uint64_t
{
    return (value + align - 1) / align * align;
}

auto CStructPlaces(const Structure& record, const std::vector<StorageLayout>& fields, const TargetDescription& target)
    -> RecordPlaces
{
    RecordPlaces out;
    out.m_Fields.resize(fields.size());
    std::uint64_t align = 1;
    if (std::string_view{target.m_Abi} != "msvc")
    {
        // clang ItaniumRecordLayoutBuilder::LayoutBitField: a bitfield that would
        // cross the aligned unit of its declared type starts at the next such unit.
        // Under any pack (bare or N) clang never pads a bitfield: it straddles
        // units (D814).
        const bool k_Packed = !record.m_CUnion && PackedCap(record.m_Annotations) != 0;
        std::uint64_t bits = 0;
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const auto k_Field = fields[i];
            const auto k_Width = BitWidth(record.m_Fields[i]);
            align = std::max(align, k_Field.m_Align);
            if (k_Width == 0)
            {
                const auto k_Offset = AlignUp((bits + 7) / 8, k_Field.m_Align);
                out.m_Fields[i] = {k_Offset, 0, 0};
                bits = (k_Offset + k_Field.m_Size) * 8;
                continue;
            }
            const auto k_Unit = k_Field.m_Align * 8;
            if (!k_Packed && bits % k_Unit + k_Width > k_Field.m_Size * 8)
            {
                bits = AlignUp(bits, k_Unit);
            }
            out.m_Fields[i] = {bits / 8, bits % 8, k_Width};
            bits += k_Width;
        }
        out.m_Whole = {AlignUp((bits + 7) / 8, align), align};
        return out;
    }
    // clang MicrosoftRecordLayoutBuilder::layoutBitField: units never straddle
    // and only a bitfield of the same declared size shares the open unit.
    std::uint64_t size = 0;
    std::uint64_t unitSize = 0;
    std::uint64_t remaining = 0;
    bool open = false;
    for (size_t i = 0; i < fields.size(); ++i)
    {
        const auto k_Field = fields[i];
        const auto k_Width = BitWidth(record.m_Fields[i]);
        if (k_Width != 0 && open && unitSize == k_Field.m_Size && k_Width <= remaining)
        {
            const auto k_At = size * 8 - remaining;
            out.m_Fields[i] = {k_At / 8, k_At % 8, k_Width};
            remaining -= k_Width;
            continue;
        }
        align = std::max(align, k_Field.m_Align);
        const auto k_Offset = AlignUp(size, k_Field.m_Align);
        size = k_Offset + k_Field.m_Size;
        open = k_Width != 0;
        unitSize = k_Field.m_Size;
        remaining = open ? k_Field.m_Size * 8 - k_Width : 0;
        out.m_Fields[i] = {k_Offset, 0, k_Width};
    }
    out.m_Whole = {AlignUp(size, align), align};
    return out;
}

} // namespace Agni::Layout
