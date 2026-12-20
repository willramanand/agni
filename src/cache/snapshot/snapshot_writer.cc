#include "cache/snapshot/snapshot_writer.h"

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
#include "cache/snapshot/binary.h"
#include "cache/snapshot/format.h"
#include "cache/snapshot/model_writer.h"
#include "cache/snapshot/pointer_lookup.h"
#include "cache/snapshot/program_tables.h"
#include "cache/snapshot/snapshot_store.h"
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
    const auto& u = *program.units[i];
    if (!u.source || !u.source->m_Diagnostics.empty() ||
        !u.source->m_Warnings.empty() || (!is_pkg_mode && !u.embedded.empty()) ||
        !u.module.embeds.empty() || !u.module.condition_blocks.empty()) {
      return fail_snap("unit_not_clean_or_embeds");
    }
    const auto refuse_async = [&](const Function& f, const char* why) {
      if (strict_std_audit) {
        std::fprintf(stderr, "internal: std.cxmod refuses %s: %s `%s`\n",
                     u.module.name.c_str(), why, f.name.c_str());
        std::fflush(stderr);
        std::_Exit(70);
      }
      return std::nullopt;
    };
    for (const auto& f : u.module.functions) {
      if (f.summary_skipped || f.lazy_body.m_End != 0) {
        return fail_snap("lazy_or_skipped_fn");
      }
      if (f.async_body || (f.async_function != (f.async_op && f.async_poll))) {
        return refuse_async(f, "async fn with incomplete wiring");
      }
    }
    for (const auto& fp : u.module.synthesized_methods) {
      if (fp && (fp->summary_skipped || fp->lazy_body.m_End != 0)) {
        return fail_snap("lazy_synth");
      }
      if (fp && fp->async_function) {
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
    const auto& u = *program.units[idx];
    std::error_code ec;
    const fs::path rel = fs::path(u.source->m_Path).lexically_relative(root_dir);
    if (rel.empty() || *rel.begin() == "..") {
      return fail_snap("bad_rel_path");
    }
    FileStatMeta st{};
    if (u.origin.m_ReadStat) {
      st = *u.origin.m_ReadStat;
    } else if (auto q = QueryFileStat(fs::path(u.source->m_Path))) {
      st = *q;
    } else {
      return fail_snap("no_stat");
    }
    if (st.m_Size != u.source->m_Text.size()) {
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
                     u.module.name.c_str());
      }
      return std::nullopt;
    }

    SnapshotUnitRecord rec;
    rec.index.module_name = u.module.name;
    rec.index.rel_path = rel.generic_string();
    rec.index.runtime_path = u.runtime_path;
    Hasher sh;
    sh.Update(u.source->m_Text);
    rec.index.source_blake3 = sh.GetDigest();
    rec.index.stat = st;
    rec.index.stored_at_ns = now_ns;
    std::set<std::string> deps;
    for (const auto& [_, dep_idx] : u.imports) {
      if (dep_idx < program.units.size() &&
          ptrs.std_modules.contains(program.units[dep_idx]->module.name)) {
        deps.insert(program.units[dep_idx]->module.name);
      }
    }
    for (const auto& [_, sym] : u.imported_symbols) {
      if (sym.unit < program.units.size() &&
          ptrs.std_modules.contains(program.units[sym.unit]->module.name)) {
        deps.insert(program.units[sym.unit]->module.name);
      }
    }
    rec.index.dep_modules = ToSortedVec(deps);
    rec.source_bytes = u.source->m_Text;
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
  pt.has_const_for = program.has_const_for;
  // Persist strictly `shipped_std` budget spend so union-merged snapshots never
  // accumulate user/root `alias_result_positions` or `type_name_bytes_spent`
  // across projects.
  pt.alias_result_positions = is_pkg_mode ? 0 : program.std_result_positions;
  uint64_t std_type_name_bytes = 0;
  std::unordered_set<std::string> owned_nominals;
  for (const size_t idx : valid_unit_indices) {
    const auto& u = *program.units[idx];
    if (is_pkg_mode) {
      if (u.package_result_positions > SIZE_MAX - pt.alias_result_positions) {
        return fail_snap("result_budget_overflow");
      }
      pt.alias_result_positions += u.package_result_positions;
    }
    for (const auto& st : u.module.structures) {
      std_type_name_bytes += st.type.name.str().size();
      owned_nominals.insert(st.type.name.str());
    }
    for (const auto& en : u.module.enumerations) {
      std_type_name_bytes += en.type.name.str().size();
      owned_nominals.insert(en.type.name.str());
    }
  }
  for (const Structure* s : selection.keep_struct_insts) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Enumeration* e : selection.keep_enum_insts) {
    std_type_name_bytes += e->type.name.str().size();
  }
  for (const Structure* s : selection.keep_tuples) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Structure* s : selection.keep_closures) {
    std_type_name_bytes += s->type.name.str().size();
  }
  for (const Enumeration* rs : selection.keep_results) {
    std_type_name_bytes += rs->name.size();
  }
  pt.type_name_bytes_spent = std_type_name_bytes;

  // Closure envs before struct instances: an env instance whose template entry
  // was not written is dropped (its by-name ref would fail every hydrate ->
  // abort_all).
  std::unordered_set<const Structure*> written_envs;
  for (const Structure* s : selection.keep_closures) {
    std::set<std::string> deps = instance_deps.at(s->type.name.str());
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
    owned_nominals.insert(s->type.name.str());
    pt.closure_environments.push_back(
        {s->type.name.str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  // G5.0: a std async fn's unit blob names its operation type by name; without
  // that entry every hydrate of the unit aborts (a permanent warm miss). Refuse
  // to publish instead; under the STRICT audit fail loudly with the dropped
  // operation types.
  std::unordered_set<std::string> std_async_ops;
  // keep_closures (a vector) drives the walk, not the pointer-keyed
  // written_envs: iteration order never depends on allocation addresses.
  for (const Structure* s : selection.keep_closures) {
    if (s->async_fn && written_envs.contains(s)) {
      std_async_ops.insert(s->type.name.str());
    }
  }
  {
    std::vector<std::string> dropped_ops;
    // (Synthesized methods are never async: the unit refusal above rejects one
    // that is.)
    for (const size_t idx : valid_unit_indices) {
      for (const auto& f : program.units[idx]->module.functions) {
        if (f.async_function && !written_envs.contains(f.async_op)) {
          dropped_ops.push_back(f.async_op->type.name.str());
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
    if (ptrs.closure_env_to_mod.contains(s->instance_of) &&
        !written_envs.contains(s->instance_of)) {
      selection.unwritable.push_back(s->type.name.str());
      continue;
    }
    std::set<std::string> deps = instance_deps.at(s->type.name.str());
    const bool parametric = s->type.traits && s->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (s->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteStructure(*s, true);
    if (!aw.ok || bw.failed_) {
      selection.unwritable.push_back(s->type.name.str());
      continue;
    }
    owned_nominals.insert(s->type.name.str());
    pt.struct_instances.push_back(
        {s->type.name.str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  for (const Enumeration* e : selection.keep_enum_insts) {
    std::set<std::string> deps = instance_deps.at(e->type.name.str());
    const bool parametric = e->type.traits && e->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (e->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteEnumeration(*e, true);
    if (!aw.ok || bw.failed_) {
      selection.unwritable.push_back(e->type.name.str());
      continue;
    }
    owned_nominals.insert(e->type.name.str());
    pt.enum_instances.push_back(
        {e->type.name.str(), ToSortedVec(deps), bw.FinishWithStrings()});
  }
  for (const Structure* s : selection.keep_tuples) {
    std::set<std::string> deps = instance_deps.at(s->type.name.str());
    // A reused tuple's fallback unit can be std even if the tuple occurs in
    // this package's API. Fresh tuples retain their real creator below:
    // pulling in tuples from a fresh std check would preempt its trait pass.
    const bool parametric = s->type.traits && s->type.traits->parametric;
    bool pkg_keep_tuple = (s->snapshot_hydrated && !parametric) ||
                          touches_owned(deps) || deps.empty();
    if (!pkg_keep_tuple && s->generic_unit) {
      if (const auto uit = ptrs.unit_to_mod.find(s->generic_unit);
          uit != ptrs.unit_to_mod.end()) {
        pkg_keep_tuple = ptrs.std_modules.contains(uit->second);
      }
    }
    if (is_pkg_mode &&
        (!pkg_keep_tuple || (s->snapshot_hydrated && parametric))) {
      continue;
    }
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteStructure(*s, true);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    owned_nominals.insert(s->type.name.str());
    pt.tuple_structures.push_back(
        {s->type.name.str(), ToSortedVec(deps), bw.FinishWithStrings()});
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
    std::set<std::string> deps = instance_deps.at(rs->name);
    const bool parametric = rs->type.traits && rs->type.traits->parametric;
    if (is_pkg_mode && parametric &&
        (rs->snapshot_hydrated || !touches_owned(deps))) {
      continue;
    }
    const std::string norm_mod =
        ptrs.std_modules.contains(rs->module_name)
            ? rs->module_name
            : (deps.empty() ? (is_pkg_mode ? *ptrs.std_modules.begin()
                                           : std::string("std"))
                            : *deps.begin());
    BinWriter bw;
    AstWriter aw{bw, ptrs, true, &deps};
    aw.WriteEnumeration(*rs, true, &norm_mod);
    if (!aw.ok || bw.failed_) {
      continue;
    }
    owned_nominals.insert(rs->name);
    pt.result_shapes.push_back(
        {rs->name, ToSortedVec(deps), bw.FinishWithStrings()});
  }

  if (program.nominal_layouts) {
    for (const auto& [k, lay] : *program.nominal_layouts) {
      if (is_pkg_mode ? owned_nominals.contains(k)
                      : pure_nominals.contains(k)) {
        pt.nominal_layouts.emplace(k, lay);
      }
    }
  }
  if (program.nominal_depths) {
    for (const auto& [k, d] : *program.nominal_depths) {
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
  if (!program.phases_complete || !program.borrows_checked ||
      program.units.empty() || program.units[0]->shipped_std ||
      std_root.empty()) {
    return std::nullopt;
  }
  const PtrLookup ptrs = PtrLookup::Build(program);
  std::vector<size_t> std_unit_indices;
  for (size_t i = 1; i < program.units.size(); ++i) {
    if (program.units[i]->shipped_std) {
      std_unit_indices.push_back(i);
    }
  }
  return SerializeSnapshotImpl(secret, context_digest, program, std_root, ptrs,
                               std_unit_indices, existing_to_merge, false);
}

}  // namespace Agni
