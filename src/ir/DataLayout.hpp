#pragma once

#include <cstdint>
#include <vector>

#include "model/StorageLayout.hpp"

namespace Agni
{

struct Program;
struct Type;
struct Structure;
// Natural storage of a checked value type, as lowering lays it out (64-bit
// targets). Sizes saturate just above `storage_limit`, so oversized nested
// arrays cannot overflow.
auto ComputeStorageLayout(const Program& program, const Type& type) -> StorageLayout;
// The layout engine's result for one laid-out non-generic record
// (LayoutReport's rows; RF2.b1 header asserts): whole storage + per field
// offset, own storage and bitfield place.
struct RecordLayout
{
    struct FieldLayout
    {
        uint64_t m_Offset = 0;
        struct StorageLayout m_Storage;
        uint64_t m_BitOffset = 0, m_BitWidth = 0;
    };
    struct StorageLayout m_Whole;
    std::vector<FieldLayout> m_Fields;
};
auto RecordLayout(const Program& program, const Structure& structure) -> RecordLayout;

} // namespace Agni
