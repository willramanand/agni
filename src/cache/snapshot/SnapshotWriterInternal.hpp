#ifndef AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_INTERNAL_HPP_
#define AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_INTERNAL_HPP_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/Digest.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::SnapshotInternal
{

struct SnapshotUnitRecord
{
    StdSnapshotUnitIndex m_Index;
    std::string m_SourceBytes;
    std::string m_BlobBytes;
};

struct PureStdSelection
{
    std::unordered_set<std::string> m_PureNominals;
    std::unordered_map<std::string, std::set<std::string>> m_InstanceDeps;
    std::vector<const Structure*> m_KeepStructInsts;
    std::vector<const Enumeration*> m_KeepEnumInsts;
    std::vector<const Structure*> m_KeepTuples;
    std::vector<const Structure*> m_KeepClosures;
    std::vector<const Enumeration*> m_KeepResults;
    std::vector<std::string> m_Unwritable;
};

auto CollectTypeStdModules(const Type& t, const Program& program, const PtrLookup& ptrs,
                           const std::unordered_set<std::string>& pureNominals,
                           const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                           std::set<std::string>& outMods) -> bool;

auto CollectTargetKeyStdModules(const std::string& rawTarget, const PtrLookup& ptrs,
                                const std::unordered_set<std::string>& pureNominals,
                                const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                                std::set<std::string>& outMods, size_t depth = 0, bool allowTypeParam = false) -> bool;

auto CollectArgsTextStdModules(std::string_view argsText, const PtrLookup& ptrs,
                               const std::unordered_set<std::string>& pureNominals,
                               const std::unordered_map<std::string, std::set<std::string>>& instanceDeps,
                               std::set<std::string>& outMods) -> bool;

auto ToSortedVec(const std::set<std::string>& s) -> std::vector<std::string>;

auto ClassifyPureStdInstances(const Program& program, const PtrLookup& ptrs, bool isPkgMode) -> PureStdSelection;

auto WriteProgramConformanceTables(const Program& program, const PtrLookup& ptrs,
                                   const std::vector<size_t>& validUnitIndices, const PureStdSelection& selection,
                                   const std::unordered_set<std::string>& ownedNominals,
                                   const std::unordered_set<const Structure*>& writtenEnvs,
                                   const std::unordered_set<std::string>& stdAsyncOps, bool isPkgMode,
                                   bool strictStdAudit, ProgramTablesBlob& pt) -> bool;

void MergeExistingSnapshot(const Digest& contextDigest, const std::filesystem::path& rootDir,
                           const StdSnapshot* existingToMerge, int64_t nowNs,
                           std::map<std::string, SnapshotUnitRecord>& mergedUnits, ProgramTablesBlob& pt);

auto AssembleSnapshotBytes(const Digest& secret, const Digest& contextDigest, const Program& program,
                           const StdSnapshot* existingToMerge, std::map<std::string, SnapshotUnitRecord>& mergedUnits,
                           const ProgramTablesBlob& pt, bool tracePkg) -> std::optional<std::string>;

} // namespace Agni::SnapshotInternal

#endif // AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_INTERNAL_HPP_
