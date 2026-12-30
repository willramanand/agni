#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "base/StringHash.hpp"
#include "model/StorageLayout.hpp"

namespace Agni::SnapshotInternal
{

// ============================================================================
// Program-Level Blob Format (for merge & subset-filtered hydration)
// ============================================================================

struct RawProgramEntry
{
    std::string m_Key;
    std::vector<std::string> m_ReqModules;
    std::string m_Payload; // opaque binary bytes (with its own string table if
                           // needed, or raw)
};

struct ProgramTablesBlob
{
    bool m_HasConstFor = false;
    uint64_t m_AliasResultPositions = 0;
    uint64_t m_TypeNameBytesSpent = 0;
    std::vector<RawProgramEntry> m_StructInstances;
    std::vector<RawProgramEntry> m_EnumInstances;
    std::vector<RawProgramEntry> m_TupleStructures;
    std::vector<RawProgramEntry> m_ClosureEnvironments;
    std::vector<RawProgramEntry> m_ResultShapes;
    std::map<std::string, StorageLayout> m_NominalLayouts;
    std::map<std::string, uint64_t> m_NominalDepths;
    std::vector<RawProgramEntry> m_Conformances;
    std::vector<RawProgramEntry> m_AssociatedTypes;
    std::vector<RawProgramEntry> m_AssociatedConsts;
    std::vector<RawProgramEntry> m_ConformanceMethods;
    std::vector<RawProgramEntry> m_ConformanceHomes;
    std::vector<RawProgramEntry> m_StructInterfaceMethods;
    std::vector<RawProgramEntry> m_ConstForReqs;
    std::vector<RawProgramEntry> m_GenericEdges;
    std::vector<RawProgramEntry> m_StaticAssertReqs;
};

auto EncodeProgramTables(const ProgramTablesBlob& pt) -> std::string;
auto DecodeProgramTables(std::string_view bytes, ProgramTablesBlob& pt) -> bool;
void MergeRawEntries(std::vector<RawProgramEntry>& dst, const std::vector<RawProgramEntry>& extra,
                     const std::unordered_set<std::string>& validModules);
auto AllReqsLive(const std::vector<std::string>& reqs, const StringUnorderedMap<size_t>& liveByMod) -> bool;

} // namespace Agni::SnapshotInternal
