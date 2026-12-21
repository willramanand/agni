#include "cache/snapshot/ProgramTables.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "model/StorageLayout.hpp"

namespace Agni::SnapshotInternal
{

namespace
{
void WriteRawEntries(BinWriter& w, const std::vector<RawProgramEntry>& v)
{
    w.WriteVarUint(v.size());
    for (const auto& e : v)
    {
        w.WriteRawString(e.m_Key);
        w.WriteVarUint(e.m_ReqModules.size());
        for (const auto& m : e.m_ReqModules)
        {
            w.WriteRawString(m);
        }
        w.WriteRawString(e.m_Payload);
    }
}

auto ReadRawEntries(BinReader& r, std::vector<RawProgramEntry>& v) -> bool
{
    const size_t k_N = r.Count(k_MaxVecItems, 3);
    if (r.m_Failed)
    {
        return false;
    }
    v.resize(k_N);
    for (size_t i = 0; i < k_N; ++i)
    {
        v[i].m_Key = r.ReadRawString();
        const size_t k_Mn = r.Count(k_StdSnapshotMaxUnits, 1);
        if (r.m_Failed)
        {
            return false;
        }
        v[i].m_ReqModules.resize(k_Mn);
        for (size_t j = 0; j < k_Mn; ++j)
        {
            v[i].m_ReqModules[j] = r.ReadRawString();
        }
        v[i].m_Payload = r.ReadRawString();
        if (r.m_Failed)
        {
            return false;
        }
    }
    return true;
}

} // namespace

auto EncodeProgramTables(const ProgramTablesBlob& pt) -> std::string
{
    BinWriter w;
    w.WriteBool(pt.m_HasConstFor);
    w.WriteVarUint(pt.m_AliasResultPositions);
    w.WriteVarUint(pt.m_TypeNameBytesSpent);
    WriteRawEntries(w, pt.m_StructInstances);
    WriteRawEntries(w, pt.m_EnumInstances);
    WriteRawEntries(w, pt.m_TupleStructures);
    WriteRawEntries(w, pt.m_ClosureEnvironments);
    WriteRawEntries(w, pt.m_ResultShapes);
    w.WriteVarUint(pt.m_NominalLayouts.size());
    for (const auto& [k_K, k_Lay] : pt.m_NominalLayouts)
    {
        w.WriteRawString(k_K);
        w.WriteVarUint(k_Lay.m_Size);
        w.WriteVarUint(k_Lay.m_Align);
    }
    w.WriteVarUint(pt.m_NominalDepths.size());
    for (const auto& [k_K, k_D] : pt.m_NominalDepths)
    {
        w.WriteRawString(k_K);
        w.WriteVarUint(k_D);
    }
    WriteRawEntries(w, pt.m_Conformances);
    WriteRawEntries(w, pt.m_AssociatedTypes);
    WriteRawEntries(w, pt.m_AssociatedConsts);
    WriteRawEntries(w, pt.m_ConformanceMethods);
    WriteRawEntries(w, pt.m_ConformanceHomes);
    WriteRawEntries(w, pt.m_StructInterfaceMethods);
    WriteRawEntries(w, pt.m_ConstForReqs);
    WriteRawEntries(w, pt.m_GenericEdges);
    WriteRawEntries(w, pt.m_StaticAssertReqs);
    return std::move(w.m_Buf);
}

auto DecodeProgramTables(std::string_view bytes, ProgramTablesBlob& pt) -> bool
{
    BinReader r(bytes.data(), bytes.size());
    pt.m_HasConstFor = r.ReadBool();
    pt.m_AliasResultPositions = r.ReadVarUint();
    pt.m_TypeNameBytesSpent = r.ReadVarUint();
    if (!ReadRawEntries(r, pt.m_StructInstances) || !ReadRawEntries(r, pt.m_EnumInstances) ||
        !ReadRawEntries(r, pt.m_TupleStructures) || !ReadRawEntries(r, pt.m_ClosureEnvironments) ||
        !ReadRawEntries(r, pt.m_ResultShapes))
    {
        return false;
    }
    {
        const size_t k_N = r.Count(k_MaxVecItems, 3);
        if (r.m_Failed)
        {
            return false;
        }
        for (size_t i = 0; i < k_N; ++i)
        {
            std::string k = r.ReadRawString();
            StorageLayout lay;
            lay.m_Size = r.ReadVarUint();
            lay.m_Align = r.ReadVarUint();
            if (r.m_Failed)
            {
                return false;
            }
            pt.m_NominalLayouts.emplace(std::move(k), lay);
        }
    }
    {
        const size_t k_N = r.Count(k_MaxVecItems, 2);
        if (r.m_Failed)
        {
            return false;
        }
        for (size_t i = 0; i < k_N; ++i)
        {
            std::string k = r.ReadRawString();
            const uint64_t k_D = r.ReadVarUint();
            if (r.m_Failed)
            {
                return false;
            }
            pt.m_NominalDepths.emplace(std::move(k), k_D);
        }
    }
    if (!ReadRawEntries(r, pt.m_Conformances) || !ReadRawEntries(r, pt.m_AssociatedTypes) ||
        !ReadRawEntries(r, pt.m_AssociatedConsts) || !ReadRawEntries(r, pt.m_ConformanceMethods) ||
        !ReadRawEntries(r, pt.m_ConformanceHomes) || !ReadRawEntries(r, pt.m_StructInterfaceMethods) ||
        !ReadRawEntries(r, pt.m_ConstForReqs) || !ReadRawEntries(r, pt.m_GenericEdges) ||
        !ReadRawEntries(r, pt.m_StaticAssertReqs))
    {
        return false;
    }
    return !r.m_Failed && r.Remaining() == 0;
}

void MergeRawEntries(std::vector<RawProgramEntry>& dst, const std::vector<RawProgramEntry>& extra,
                     const std::unordered_set<std::string>& validModules)
{
    std::unordered_set<std::string> seen;
    seen.reserve(dst.size() + extra.size());
    for (const auto& e : dst)
    {
        seen.insert(e.m_Key);
    }
    for (const auto& e : extra)
    {
        if (seen.contains(e.m_Key))
        {
            continue;
        }
        bool allValid = true;
        for (const auto& m : e.m_ReqModules)
        {
            if (!validModules.contains(m))
            {
                allValid = false;
                break;
            }
        }
        if (allValid)
        {
            seen.insert(e.m_Key);
            dst.push_back(e);
        }
    }
    std::sort(dst.begin(), dst.end(),
              [](const RawProgramEntry& a, const RawProgramEntry& b)
              {
                  return a.m_Key < b.m_Key;
              });
}

auto AllReqsLive(const std::vector<std::string>& reqs, const StringUnorderedMap<size_t>& liveByMod) -> bool
{
    for (const auto& m : reqs)
    {
        if (!liveByMod.contains(m))
        {
            return false;
        }
    }
    return true;
}

} // namespace Agni::SnapshotInternal
