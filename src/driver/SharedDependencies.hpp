#pragma once
#include <cstddef>
#include <optional>
#include <vector>

#include "link/DevDeps.hpp"

namespace Agni
{
struct BuildIdentity;
struct CacheState;
struct CguArtifacts;
struct FilePlan;
struct FileRequest;
struct LinkRuntime;
struct Partition;
struct Program;
struct ScratchDirectory;
struct Timings;

// Only omit objects and archives from the executable if a usable shared
// library contains them. Each mask follows its original link order.
struct SharedDependencies
{
    std::optional<DevDepsResult> m_Result;
    std::vector<bool> m_Units;
    std::vector<bool> m_Archives;
};

struct SharedDependencyPlan
{
    const FileRequest& m_FileRequest;
    const FilePlan& m_FilePlan;
    const BuildIdentity& m_BuildIdentity;
    const Program& m_Program;
    const Partition& m_Cgus;
    const CguArtifacts& m_Artifacts;
    const LinkRuntime& m_Runtime;
    const ScratchDirectory& m_Staging;
    CacheState& m_CacheState;
    Timings& m_Timings;
    size_t m_LinkThreads;

    [[nodiscard]]
    auto Prepare(bool windowsOs, bool usePersistentLinkCache) const -> SharedDependencies;

private:
    [[nodiscard]]
    auto Key(bool includeRuntime) const -> DevDepsKeyInput;
    void PrepareWindows(SharedDependencies& shared) const;
    void PrepareElf(SharedDependencies& shared) const;
};
} // namespace Agni
