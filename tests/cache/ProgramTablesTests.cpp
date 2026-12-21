#include "cache/snapshot/ProgramTables.hpp"

#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>

namespace
{
auto Require(bool ok, const char* message) -> bool
{
    if (!ok)
    {
        std::fprintf(stderr, "%s\n", message);
        return false;
    }
    return true;
}

auto CheckWireBytes() -> bool
{
    using Agni::SnapshotInternal::DecodeProgramTables;
    using Agni::SnapshotInternal::EncodeProgramTables;
    using Agni::SnapshotInternal::ProgramTablesBlob;

    // Nonempty first and last categories expose changes in order or framing.
    constexpr char k_Bytes[] = "\x01\x80\x01\x07" // const-for, alias positions, type-name bytes
                               "\x01\x01"
                               "S"
                               "\x01\x01"
                               "m"
                               "\x02\x00\xff"     // struct with one dependency
                               "\x00\x00\x00\x00" // enums, tuples, closures, results
                               "\x01\x01"
                               "S"
                               "\x08\x04" // layout
                               "\x01\x01"
                               "S"
                               "\x02" // depth
                               "\x00\x00\x00\x00\x00\x00\x00\x00"
                               "\x01\x01"
                               "a"
                               "\x00\x01"
                               "b"; // static assert
    const std::string_view k_Wire(k_Bytes, sizeof(k_Bytes) - 1);
    ProgramTablesBlob tables;
    tables.m_HasConstFor = true;
    tables.m_AliasResultPositions = 128;
    tables.m_TypeNameBytesSpent = 7;
    tables.m_StructInstances.push_back({"S", {"m"}, std::string("\x00\xff", 2)});
    auto& layout = tables.m_NominalLayouts["S"];
    layout.m_Size = 8;
    layout.m_Align = 4;
    tables.m_NominalDepths["S"] = 2;
    tables.m_StaticAssertReqs.push_back({"a", {}, "b"});
    if (!Require(EncodeProgramTables(tables) == k_Wire, "program tables field order"))
    {
        return false;
    }
    ProgramTablesBlob decoded;
    if (!Require(DecodeProgramTables(k_Wire, decoded), "read existing bytes"))
    {
        return false;
    }
    const auto k_LayoutIt = decoded.m_NominalLayouts.find("S");
    if (!Require(decoded.m_AliasResultPositions == 128 && decoded.m_StructInstances.size() == 1 &&
                     decoded.m_StructInstances[0].m_Payload == tables.m_StructInstances[0].m_Payload &&
                     k_LayoutIt != decoded.m_NominalLayouts.end() && k_LayoutIt->second.m_Align == 4 &&
                     decoded.m_StaticAssertReqs.size() == 1 && EncodeProgramTables(decoded) == k_Wire,
                 "re-encode existing bytes"))
    {
        return false;
    }

    for (size_t end = 0; end < k_Wire.size(); ++end)
    {
        ProgramTablesBlob truncated;
        if (!Require(!DecodeProgramTables(k_Wire.substr(0, end), truncated), "truncated tables"))
        {
            return false;
        }
    }
    ProgramTablesBlob extra;
    if (!Require(!DecodeProgramTables(std::string(k_Wire) + "!", extra), "unexpected trailing data"))
    {
        return false;
    }
    auto invalid = std::string(k_Wire);
    invalid.front() = 2;
    ProgramTablesBlob badFlag;
    return Require(!DecodeProgramTables(invalid, badFlag), "invalid boolean");
}
} // namespace

auto main() -> int
{
    return CheckWireBytes() ? 0 : 1;
}
