#include "ir/DataLayout.hpp"

#include <cstddef>
#include <vector>

#include "ir/RecordLayout.hpp"
#include "ir/TypeStorage.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"

namespace Agni
{

auto ComputeStorageLayout(const Program& program, const Type& type) -> StorageLayout
{
    return Layout::LayoutWith(type,
                              [&](const Type& named)
                              {
                                  return program.m_NominalLayouts->at(named.m_Name);
                              });
}
auto RecordLayout(const Program& program, const Structure& structure) -> struct RecordLayout
{
    struct RecordLayout out;
    out.m_Whole = program.m_NominalLayouts->at(structure.m_Type.m_Name.Str());
    struct StorageLayout running;
    std::vector<StorageLayout> owns;
    owns.reserve(structure.m_Fields.size());
    for (const auto& field : structure.m_Fields)
    {
        owns.push_back(
            Layout::FieldLayout(ComputeStorageLayout(program, field.m_Type), structure, field, *program.m_Target));
    }
    // H3.3a: bitfield records place fields by the target's C rule.
    const bool k_Bitfields = !structure.m_CUnion && Layout::HasBitfields(structure);
    const auto k_Places =
        k_Bitfields ? Layout::CStructPlaces(structure, owns, *program.m_Target) : Layout::RecordPlaces{};
    out.m_Fields.reserve(owns.size());
    for (size_t i = 0; i < owns.size(); ++i)
    {
        RecordLayout::FieldLayout field{0, owns[i], 0, 0};
        // A c union member sits at 0; a struct field where the engine's rule puts
        // it.
        field.m_Offset = structure.m_CUnion ? 0
                         : k_Bitfields      ? k_Places.m_Fields[i].m_ByteOffset
                                            : Layout::AppendField(running, owns[i]);
        if (k_Bitfields)
        {
            field.m_BitOffset = k_Places.m_Fields[i].m_BitOffset;
            field.m_BitWidth = k_Places.m_Fields[i].m_BitWidth;
        }
        out.m_Fields.push_back(field);
    }
    return out;
}

} // namespace Agni
