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

namespace Agni::snapshot_internal {

struct SnapshotUnitRecord {
  StdSnapshotUnitIndex index;
  std::string source_bytes;
  std::string blob_bytes;
};

struct PureStdSelection {
  std::unordered_set<std::string> pure_nominals;
  std::unordered_map<std::string, std::set<std::string>> instance_deps;
  std::vector<const Structure*> keep_struct_insts;
  std::vector<const Enumeration*> keep_enum_insts;
  std::vector<const Structure*> keep_tuples;
  std::vector<const Structure*> keep_closures;
  std::vector<const Enumeration*> keep_results;
  std::vector<std::string> unwritable;
};

bool CollectTypeStdModules(
    const Type& t, const Program& program, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods);

bool CollectTargetKeyStdModules(
    const std::string& raw_target, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods, size_t depth = 0,
    bool allow_type_param = false);

bool CollectArgsTextStdModules(
    std::string_view args_text, const PtrLookup& ptrs,
    const std::unordered_set<std::string>& pure_nominals,
    const std::unordered_map<std::string, std::set<std::string>>& instance_deps,
    std::set<std::string>& out_mods);

std::vector<std::string> ToSortedVec(const std::set<std::string>& s);

PureStdSelection ClassifyPureStdInstances(const Program& program,
                                          const PtrLookup& ptrs,
                                          bool is_pkg_mode);

bool WriteProgramConformanceTables(
    const Program& program, const PtrLookup& ptrs,
    const std::vector<size_t>& valid_unit_indices,
    const PureStdSelection& selection,
    const std::unordered_set<std::string>& owned_nominals,
    const std::unordered_set<const Structure*>& written_envs,
    const std::unordered_set<std::string>& std_async_ops, bool is_pkg_mode,
    bool strict_std_audit, ProgramTablesBlob& pt);

void MergeExistingSnapshot(const Digest& context_digest,
                           const std::filesystem::path& root_dir,
                           const StdSnapshot* existing_to_merge, int64_t now_ns,
                           std::map<std::string, SnapshotUnitRecord>& merged_units,
                           ProgramTablesBlob& pt);

std::optional<std::string> AssembleSnapshotBytes(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const StdSnapshot* existing_to_merge,
    std::map<std::string, SnapshotUnitRecord>& merged_units,
    const ProgramTablesBlob& pt, bool trace_pkg);

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_SNAPSHOT_WRITER_INTERNAL_HPP_
