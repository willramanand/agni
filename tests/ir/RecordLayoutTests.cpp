#include "ir/RecordLayout.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/StorageLayout.hpp"
#include "target.hpp"

namespace
{

void Require(bool condition, const char* reason)
{
    if (!condition)
    {
        throw std::runtime_error(reason);
    }
}

auto Directive(const char* name, std::uint64_t number) -> Agni::BuiltinAnnotation
{
    Agni::BuiltinAnnotation directive{};
    directive.m_Space = "layout";
    directive.m_Name = name;
    directive.m_Number = number;
    return directive;
}

void CheckAlignment()
{
    const auto k_Raised = Agni::Layout::Aligned({9, 1}, 8);
    Require(k_Raised.m_Size == 16 && k_Raised.m_Align == 8, "record alignment and size");
    const auto k_Field = Agni::Layout::FieldAligned({9, 1}, 8);
    Require(k_Field.m_Size == 9 && k_Field.m_Align == 8, "field alignment preserves size");
    const auto k_Kept = Agni::Layout::Aligned({16, 8}, 4);
    Require(k_Kept.m_Size == 16 && k_Kept.m_Align == 8, "alignment never decreases");
    constexpr auto k_Max = std::numeric_limits<std::uint64_t>::max();
    Require(Agni::Layout::Aligned({k_Max, 1}, 8).m_Size == k_Max, "saturated size");
    const auto k_Combined = Agni::Layout::UnionOf({{16, 8}, {17, 1}});
    Require(k_Combined.m_Size == 24 && k_Combined.m_Align == 8, "union tail padding");
}

void CheckTargets()
{
    Agni::TargetDescription itanium{};
    itanium.abi = "itanium";
    Agni::TargetDescription msvc{};
    msvc.abi = "msvc";
    Agni::Structure record{};
    record.m_CLayout = true;
    record.m_Fields.resize(2);
    record.m_Fields[0].m_Annotations = {Directive("bits", 3)};
    record.m_Fields[1].m_Annotations = {Directive("bits", 5)};
    const std::vector<Agni::StorageLayout> k_Storage = {{1, 1}, {4, 4}};
    const auto k_Shared = Agni::Layout::CStructPlaces(record, k_Storage, itanium);
    Require(k_Shared.m_Fields[1].m_ByteOffset == 0 && k_Shared.m_Fields[1].m_BitOffset == 3 &&
                k_Shared.m_Fields[1].m_BitWidth == 5 && k_Shared.m_Whole.m_Size == 4 && k_Shared.m_Whole.m_Align == 4,
            "Itanium shares bitfield units across declared types");
    const auto k_Separate = Agni::Layout::CStructPlaces(record, k_Storage, msvc);
    Require(k_Separate.m_Fields[1].m_ByteOffset == 4 && k_Separate.m_Fields[1].m_BitOffset == 0 &&
                k_Separate.m_Whole.m_Size == 8 && k_Separate.m_Whole.m_Align == 4,
            "MSVC opens a new bitfield unit when the declared size changes");

    record.m_Annotations = {Directive("packed", 2)};
    auto& field = record.m_Fields[1];
    field.m_Annotations = {Directive("align", 8)};
    Require(Agni::Layout::FieldAlignment(4, record, field, itanium) == 2,
            "Itanium pragma pack limits an explicit raise");
    Require(Agni::Layout::FieldAlignment(4, record, field, msvc) == 8, "MSVC preserves an explicit raise");
    record.m_Annotations.front().m_Number.reset();
    Require(Agni::Layout::FieldAlignment(4, record, field, itanium) == 8, "bare packed preserves an explicit raise");
}
} // namespace

auto main() -> int
{
    try
    {
        CheckAlignment();
        CheckTargets();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
