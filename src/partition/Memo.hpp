#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

// A replayable placement describes functions and types by stable identity.
// It owns all names and indices independently of the live program and arena.
struct MemoFnRef
{
    uint32_t m_Unit = 0;
    std::string m_LinkName;
    auto operator==(const MemoFnRef&) const -> bool = default;
};

struct MemoInstanceSpec
{
    uint32_t m_Unit = 0;
    bool m_IsAsyncPoll = false;
    std::string m_TemplateLinkName;
    std::string m_LinkName;
    std::vector<std::string> m_EncodedArgs;
    std::vector<std::string> m_LayoutTypes;
    auto operator==(const MemoInstanceSpec&) const -> bool = default;
};

struct MemoCguSpec
{
    uint32_t m_Unit = 0;
    uint32_t m_Bucket = 0;
    uint32_t m_Buckets = 1;
    bool m_Entry = false;
    bool m_WholeProgram = false;
    bool m_Statics = false;
    bool m_Instances = false;
    bool m_StdInstances = false;
    std::vector<MemoFnRef> m_NonGenericFns;
    std::vector<uint32_t> m_PlacedInstances;
    std::vector<uint32_t> m_Providers;
    std::vector<MemoFnRef> m_GenericProviders;
    std::vector<std::string> m_LayoutTypes;
    auto operator==(const MemoCguSpec&) const -> bool = default;
};

struct PartitionMemo
{
    Digest m_SlotKey{};
    Digest m_ProgramDigest{};
    bool m_InstancesOwned = false;
    bool m_CrossUnitInline = false;
    bool m_ReachabilityPruned = false;
    uint64_t m_InstancesPlaced = 0;
    std::vector<Digest> m_UnitInputs;
    std::vector<Digest> m_UnitPlacements;
    std::vector<std::string> m_ExportedFns;
    std::vector<MemoFnRef> m_ReachedExternFunctions;
    std::vector<MemoFnRef> m_ReachedExternGlobals;
    std::vector<MemoFnRef> m_ConstForFns;
    std::vector<MemoInstanceSpec> m_Instances;
    std::vector<MemoCguSpec> m_Cgus;
    auto operator==(const PartitionMemo&) const -> bool = default;
};

} // namespace Agni
