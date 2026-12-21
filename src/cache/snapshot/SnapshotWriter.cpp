#include "cache/snapshot/SnapshotWriter.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "base/FileMetadata.hpp"
#include "base/Hash.hpp"
#include "cache/snapshot/SnapshotWriterInternal.hpp"
#include "cache/snapshot/Binary.hpp"
#include "cache/snapshot/Format.hpp"
#include "cache/snapshot/ModelWriter.hpp"
#include "cache/snapshot/PointerLookup.hpp"
#include "cache/snapshot/ProgramTables.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "platform/Environment.hpp"
#include "platform/FileStat.hpp"

namespace Agni {

namespace fs = std::filesystem;

namespace snapshot_internal {

std::optional<std::string> SerializeSnapshotImpl(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const fs::path& root_dir, const PtrLookup& ptrs,
    const std::vector<size_t>& owned_unit_indices,
    const StdSnapshot* existing_to_merge, bool is_pkg_mode) {
  const bool trace_pkg = [&] {
    if (!is_pkg_mode) {
      return false;
    }
    const auto trace = TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
    return trace && *trace == "1";
  }();
  auto fail_snap = [&](const char* why) -> std::optional<std::string> {
    if (trace_pkg) {
      std::fprintf(stderr, "[pkg-snap] fail_snap: %s\n", why);
    }
    return std::nullopt;
  };
  if (ptrs.std_modules.empty() || owned_unit_indices.empty() ||
      owned_unit_indices.size() > kStdSnapshotMaxUnits) {
    return fail_snap("empty_or_too_many_units");
  }

  const bool strict_std_audit = [&] {
    if (is_pkg_mode) {
      return false;
    }
    const auto strict =
        TryEnvironmentValue("AGNI_INTERNAL_STD_SNAPSHOT_STRICT");
    return strict && *strict == "1";
  }();

  // Refuse if any owned unit had diagnostics, warnings, summary-skipped bodies
  // or embeds â€” a snapshot must be 100% clean, complete, and self-contained.
  std::vector<size_t> valid_unit_indices;
  valid_unit_indices.reserve(owned_unit_indices.size());
  for (const size_t i : owned_unit_indices) {
    const auto& u = *program.m_Units[i];
    if (!u.m_Source || !u.m_Source->m_Diagnostics.empty() ||
        !u.m_Source->m_Warnings.empty() || (!is_pkg_mode && !u.m_Embedded.empty()) ||
        !u.m_Module.m_Embeds.empty() || !u.m_Module.m_ConditionBlocks.empty()) {
      return fail_snap("unit_not_clean_or_embeds");
    }
    const auto refuse_async = [&](const Function& f, const char* why) {
      if (strict_std_audit) {
        std::fprintf(stderr, "internal: std.cxmod refuses %s: %s `%s`\n",
                     u.m_Module.m_Name.c_str(), why, f.m_Name.c_str());
        std::fflush(stderr);
        std::_Exit(70);
      }
      return std::nullopt;
    };
    for (const auto& f : u.m_Module.m_Functions) {
      if (f.m_SummarySkipped || f.m_LazyBody.m_End != 0) {
        return fail_snap("lazy_or_skipped_fn");
      }
      if (f.m_AsyncBody || (f.m_AsyncFunction != (f.m_AsyncOp && f.m_AsyncPoll))) {
        return refuse_async(f, "async fn with incomplete wiring");
      }
    }
    for (const auto& fp : u.m_Module.m_SynthesizedMethods) {
      if (fp && (fp->m_SummarySkipped || fp->m_LazyBody.m_End != 0)) {
        return fail_snap("lazy_synth");
      }
      if (fp && fp->m_AsyncFunction) {
        return refuse_async(*fp, "synthesized async method");
      }
    }
    valid_unit_indices.push_back(i);
  }

  auto touches_owned = [&](const std::set<std::string>& deps) -> bool {
    if (!is_pkg_mode) {
      return true;
    }
    for (const auto& d : deps) {
      if (ptrs.std_modules.contains(d)) {
        return true;
      }
    }
    return false;
  };

  // 1. Serialize each fresh owned unit into a self-contained blob.
  std::map<std::string, SnapshotUnitRecord> merged_units;
  const int64_t now_ns = StdSnapshotNowNs();

  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.m_Units[idx];
    std::error_code ec;
    const fs::path rel = fs::path(u.m_Source->m_Path).lexically_relative(root_dir);
    if (rel.empty() || *rel.begin() == "..") {
      return fail_snap("bad_rel_path");
    }
    FileStatMeta st{};
    if (u.m_Origin.m_ReadStat) {
      st = *u.m_Origin.m_ReadStat;
    } else if (auto q = QueryFileStat(fs::path(u.m_Source->m_Path))) {
      st = *q;
    } else {
      return fail_snap("no_stat");
    }
    if (st.m_Size != u.m_Source->m_Text.size()) {
      return fail_snap("stat_size_mismatch");
    }

    BinWriter bw;
    AstWriter aw{bw, ptrs, true};
    aw.WriteUnitBlob(u, is_pkg_mode);
    if (!aw.ok || bw.failed_) {
      if (const auto trace =
              TryEnvironmentValue("AGNI_INTERNAL_TRACE_PKG_SNAP");
          trace && *trace == "1") {
        std::fprintf(stderr, "[pkg-snap] drop unit blob: %s\n",
                     u.m_Module.m_Name.c_str());
      }
      return std::nullopt;
    }

    SnapshotUnitRecord rec;
    rec.index.module_name = u.m_Module.m_Name;
    rec.index.rel_path = rel.generic_string();
    rec.index.runtime_path = u.m_RuntimePath;
    Hasher sh;
    sh.Update(u.m_Source->m_Text);
    rec.index.source_blake3 = sh.GetDigest();
    rec.index.stat = st;
    rec.index.stored_at_ns = now_ns;
    std::set<std::string> deps;
    for (const auto& [_, dep_idx] : u.m_Imports) {
      if (dep_idx < program.m_Units.size() &&
          ptrs.std_modules.contains(program.m_Units[dep_idx]->m_Module.m_Name)) {
        deps.insert(program.m_Units[dep_idx]->m_Module.m_Name);
      }
    }
    for (const auto& [_, sym] : u.m_ImportedSymbols) {
      if (sym.m_Unit < program.m_Units.size() &&
          ptrs.std_modules.contains(program.m_Units[sym.m_Unit]->m_Module.m_Name)) {
        deps.insert(program.m_Units[sym.m_Unit]->m_Module.m_Name);
      }
    }
    rec.index.dep_modules = ToSortedVec(deps);
    rec.source_bytes = u.m_Source->m_Text;
    rec.blob_bytes = bw.FinishWithStrings();
    merged_units.emplace(rec.index.module_name, std::move(rec));
  }

  // 2. Classify pure-`shipped_std` instances / tuples / closure envs / result
  // shapes (fixpoint).
  PureStdSelection selection =
      ClassifyPureStdInstances(program, ptrs, is_pkg_mode);
  const auto& pure_nominals = selection.pure_nominals;
  const auto& instance_deps = selection.instance_deps;

  // 3. Serialize Program-level tables into `ProgramTablesBlob`.
  ProgramTablesBlob pt;
  pt.has_const_for = program.m_HasConstFor;
  // Persist strictly `shipped_std` budget spend so union-merged snapshots never
  // accumulate user/root `alias_result_positions` or `type_name_bytes_spent`
  // across projects.
  pt.alias_result_positions = is_pkg_mode ? 0 : program.m_StdResultPositions;
  uint64_t std_type_name_bytes = 0;
  std::unordered_set<std::string> owned_nominals;
  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.m_Units[idx];
    if (is_pkg_mode) {
      if (u.m_PackageResultPositions > SIZE_MAX - pt.alias_result_positions) {
        return fail_snap("result_budget_overflow");
      }
      pt.alias_result_positions += u.m_PackageResultPositions;
    }
    for (const auto& st : u.m_Module.m_Structures) {
      std_type_name_bytes += st.m_Type.m_Name.Str().size();
      owned_nominals.insert(st.m_Type.m_Name.Str());
    }
    for (const auto& en : u.m_Module.m_Enumerations) {
      std_type_name_bytes += en.m_Type.m_Name.Str().size();
      owned_nominals.insert(en.m_Type.m_Name.Str());
    }
  }
  for (const Structure* s : selection.keep_struct_insts) {
    std_type_name_bytes += s->m_Type.m_Name.Str().size();
  }
  for (const Enumeration* e : selection.keep_enum_insts) {
    std_type_name_bytes += e->m_Type.m_Name.Str().size();
  }
  for (const Structure* s : selection.keep_tuples) {
    std_type_name_bytes += s->m_Type.m_Name.Str().size();
  }
  for (const Structure* s : selection.keep_closures) {
    std_type_name_bytes += s->m_Type.m_Name.Str().size();
  }
  for (const Enumeration* rs : selection.keep_results) {
    std_type_name_bytes += rs->m_Name.size();
  }
  pt.type_name_bytes_spent = std_type_name_bytes;

  // Closure envs before struct instances: an env instance whose template entry
  // was not written is dropped (its by-name ref would fail every hydrate ->
  // abort_all).
  std::unordered_set<const Structure*> written_envs;
  for (const Structure* s : selection.keep_closures) {
    std::set<std::string> deps = instance_deps.at(s->m_Type.m_Name.Str());
    if (!touches_owned(deps)) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteStructure(*s, true);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    written_envs.insert(s);
    owned_nominals.insert(s->m_Type.m_Name.Str());
    pt.closure_environments.push_back(
        {s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  // G5.0: a std async fn's unit blob names its operation type by name; without
  // that entry every hydrate of the unit aborts (a permanent warm miss). Refuse
  // to publish instead; under the STRICT audit fail loudly with the dropped
  // operation types.
  std::unordered_set<std::string> std_async_ops;
  // keep_closures (a vector) drives the walk, not the pointer-keyed
  // written_envs: iteration order never depends on allocation addresses.
  for (const Structure* s : selection.keep_closures) {
    if (s->m_AsyncFn && written_envs.contains(s)) {
      std_async_ops.insert(s->m_Type.m_Name.Str());
    }
  }
  {
    std::vector<std::string> dropped_ops;
    // (Synthesized methods are never async: the unit refusal above rejects one
    // that is.)
    for (const size_t idx : valid_unit_indices) {
      for (const auto& f : program.m_Units[idx]->m_Module.m_Functions) {
        if (f.m_AsyncFunction && !written_envs.contains(f.m_AsyncOp)) {
          dropped_ops.push_back(f.m_AsyncOp->m_Type.m_Name.Str());
        }
      }
    }
    if (!dropped_ops.empty()) {
      if (strict_std_audit) {
        std::string names;
        for (const auto& n : dropped_ops) {
          names += (names.empty() ? "" : ", ") + n;
        }
        std::fprintf(stderr,
                     "internal: std.cxmod drops %zu std async operation "
                     "type(s) it cannot "
                     "write: %s\n",
                     dropped_ops.size(), names.c_str());
        std::fflush(stderr);
        std::_Exit(70);
      }
      return std::nullopt;
    }
  }
  // A package may have reused a concrete instance from a warm std or upstream
  // snapshot. The consuming build can start with a cold or narrower snapshot.
  // Keep the same concrete instances as a fresh check so reachability sees
  // their destructors. The loader coalesces by name after upstream hydration.
  // Parametric instances still belong to the modules defining their parameters.
  for (const Structure* s : selection.keep_struct_insts) {
    if (ptrs.closure_env_to_mod.contains(s->m_InstanceOf) &&
        !written_envs.contains(s->m_InstanceOf)) {
      selection.unwritable.push_back(s->m_Type.m_Name.Str());
      continue;
    }
    std::set<std::string> deps = instance_deps.at(s->m_Type.m_Name.Str());
    const bool parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
    if (is_pkg_mode && parametric &&
        (s->m_SnapshotHydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteStructure(*s, true);
    if (!aw.ok || bw.failed_) {
      selection.unwritable.push_back(s->m_Type.m_Name.Str());
      continue;
    }
    owned_nominals.insert(s->m_Type.m_Name.Str());
    pt.struct_instances.push_back(
        {s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  for (const Enumeration* e : selection.keep_enum_insts) {
    std::set<std::string> deps = instance_deps.at(e->m_Type.m_Name.Str());
    const bool parametric = e->m_Type.m_Traits && e->m_Type.m_Traits->m_Parametric;
    if (is_pkg_mode && parametric &&
        (e->m_SnapshotHydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteEnumeration(*e, true);
    if (!aw.ok || bw.failed_) {
      selection.unwritable.push_back(e->m_Type.m_Name.Str());
      continue;
    }
    owned_nominals.insert(e->m_Type.m_Name.Str());
    pt.enum_instances.push_back(
        {e->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  for (const Structure* s : selection.keep_tuples) {
    std::set<std::string> deps = instance_deps.at(s->m_Type.m_Name.Str());
    // A reused tuple's fallback unit can be std even if the tuple occurs in
    // this package's API. Fresh tuples retain their real creator below:
    // pulling in tuples from a fresh std check would preempt its trait pass.
    const bool parametric = s->m_Type.m_Traits && s->m_Type.m_Traits->m_Parametric;
    bool pkg_keep_tuple = (s->m_SnapshotHydrated && !parametric) ||
                          touches_owned(deps) || deps.empty();
    if (!pkg_keep_tuple && s->m_GenericUnit) {
      if (const auto uit = ptrs.unit_to_mod.find(s->m_GenericUnit);
          uit != ptrs.unit_to_mod.end()) {
        pkg_keep_tuple = ptrs.std_modules.contains(uit->second);
      }
    }
    if (is_pkg_mode &&
        (!pkg_keep_tuple || (s->m_SnapshotHydrated && parametric))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteStructure(*s, true);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    owned_nominals.insert(s->m_Type.m_Name.Str());
    pt.tuple_structures.push_back(
        {s->m_Type.m_Name.Str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  // Debug assert (lanes / tests): a std-pure instance the snapshot cannot carry
  // is a warm-build miss waiting to happen; fail loudly instead of publishing
  // without it.
  if (!selection.unwritable.empty() && strict_std_audit) {
    std::string names;
    for (const auto& n : selection.unwritable) {
      names += (names.empty() ? "" : ", ") + n;
    }
    std::fprintf(
        stderr,
        "internal: std.cxmod drops %zu std instance(s) it cannot write: %s\n",
        selection.unwritable.size(), names.c_str());
    std::fflush(stderr);
    std::_Exit(70);
  }
  for (const Enumeration* rs : selection.keep_results) {
    std::set<std::string> deps = instance_deps.at(rs->m_Name);
    const bool parametric = rs->m_Type.m_Traits && rs->m_Type.m_Traits->m_Parametric;
    if (is_pkg_mode && parametric &&
        (rs->m_SnapshotHydrated || !touches_owned(deps))) {
      continue;
    }
    const std::string norm_mod =
        ptrs.std_modules.contains(rs->m_ModuleName)
            ? rs->m_ModuleName
            : (deps.empty() ? (is_pkg_mode ? *ptrs.std_modules.begin()
                                           : std::string("std"))
                            : *deps.begin());
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteEnumeration(*rs, true, &norm_mod);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    owned_nominals.insert(rs->m_Name);
    pt.result_shapes.push_back(
        {rs->m_Name, ToSortedVec(deps), bw.FinishWithStrings()});
  }

  if (program.m_NominalLayouts) {
    for (const auto& [k, lay] : *program.m_NominalLayouts) {
      if (is_pkg_mode ? owned_nominals.contains(k)
                      : pure_nominals.contains(k)) {
        pt.nominal_layouts.emplace(k, lay);
      }
    }
  }
  if (program.m_NominalDepths) {
    for (const auto& [k, d] : *program.m_NominalDepths) {
      if (is_pkg_mode ? owned_nominals.contains(k)
                      : pure_nominals.contains(k)) {
        pt.nominal_depths.emplace(k, d);
      }
    }
  }

  if (!WriteProgramConformanceTables(program, ptrs, valid_unit_indices,
                                     selection, owned_nominals, written_envs,
                                     std_async_ops, is_pkg_mode,
                                     strict_std_audit, pt)) {
    return std::nullopt;
  }

  // 4. Optional union-merge of untouched valid units & Program tables from
  // `existing_to_merge`.
  MergeExistingSnapshot(context_digest, root_dir, existing_to_merge, now_ns,
                        merged_units, pt);

  // 5. Assemble final binary file.
  return AssembleSnapshotBytes(secret, context_digest, program,
                               existing_to_merge, merged_units, pt, trace_pkg);
}

}  // namespace snapshot_internal

using snapshot_internal::PtrLookup;
using snapshot_internal::SerializeSnapshotImpl;

std::optional<std::string> SerializeStdSnapshot(
    const Digest& secret, const Digest& context_digest, const Program& program,
    const fs::path& std_root, const StdSnapshot* existing_to_merge) {
  if (!program.m_PhasesComplete || !program.m_BorrowsChecked ||
      program.m_Units.empty() || program.m_Units[0]->m_ShippedStd ||
      std_root.empty()) {
    return std::nullopt;
  }
  const PtrLookup ptrs = PtrLookup::Build(program);
  std::vector<size_t> std_unit_indices;
  for (size_t i = 1; i < program.m_Units.size(); ++i) {
    if (program.m_Units[i]->m_ShippedStd) {
      std_unit_indices.push_back(i);
    }
  }
  return SerializeSnapshotImpl(secret, context_digest, program, std_root, ptrs,
                               std_unit_indices, existing_to_merge, false);
}

}  // namespace Agni
