#include "driver/warm_store.h"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "cache/summary.h"
#include "daemon/warm_program.h"
#include "diagnostics/diagnostic.h"
#include "driver/dependencies.h"
#include "driver/warm_recheck.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/unit.h"
#include "source/source_file.h"
#include "source/source_limits.h"

namespace crux {
namespace {
// Async frames can point into a transient partition after code generation.
bool HasAsyncFrames(const Program& program) {
  if (program.partition_mutated_async) {
    return true;
  }
  for (const auto& u : program.units) {
    for (const auto& f : u->module.functions) {
      if (f.async_function) {
        return true;
      }
    }
  }
  return false;
}
void CaptureUnitWarnings(const Program& prog, const Source& root_src,
                         std::vector<std::vector<Diagnostic>>& out_units,
                         std::vector<Diagnostic>& out_extra) {
  const std::size_t n = prog.units.size();
  out_units.assign(n, {});
  out_extra.clear();
  std::unordered_map<std::string, std::size_t> unit_order;
  unit_order.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    unit_order.emplace(prog.units[i]->source->path, i);
  }
  for (const auto& w : root_src.warnings) {
    if (!w.location || w.location->file == root_src.path) {
      if (n > 0) {
        out_units[0].push_back(w);
      }
    } else {
      const auto it = unit_order.find(w.location->file);
      if (it != unit_order.end()) {
        out_units[it->second].push_back(w);
      } else {
        out_extra.push_back(w);
      }
    }
  }
  for (std::size_t i = 1; i < n; ++i) {
    for (const auto& w : prog.units[i]->source->warnings) {
      out_units[i].push_back(w);
    }
  }
}

void CaptureBuildData(WarmProgramEntry& entry, const Program& program,
                      WarmBuildData& data) {
  if (data.summaries) {
    for (std::size_t i = 0; i < program.units.size(); ++i) {
      entry.unit_had_skipped_bodies[i] = data.summaries->skips(i) ? 1 : 0;
    }
  }
  entry.secret = data.secret;
  if (!data.unit_inputs.empty() &&
      data.unit_inputs.size() == program.units.size()) {
    entry.unit_inputs = std::move(data.unit_inputs);
  } else {
    entry.unit_inputs.clear();
  }
  entry.source_fingerprints = std::move(data.source_fingerprints);
  entry.source_digests = std::move(data.saved_source_digests);
  if (program.interface_surfaces) {
    entry.interface_surface_hashes = program.interface_surfaces->hashes;
    entry.interface_fingerprints =
        program.interface_surfaces->interface_fingerprints;
    entry.units_by_module = program.interface_surfaces->units_by_module;
  }
  entry.cached_summary_reach = std::move(data.summary_reach);
  if (data.summaries && data.summaries->skipped_units > 0 &&
      !data.summaries->predict.empty()) {
    auto bs = std::make_unique<BodySummaries>();
    bs->predict = data.summaries->predict;
    entry.cached_body_summaries = std::move(bs);
  } else {
    entry.cached_body_summaries.reset();
  }
}

void RefreshHashes(WarmProgramEntry& entry, const WarmBuildData& data,
                   std::size_t u) {
  if (!data.unit_inputs.empty() && u < data.unit_inputs.size() &&
      u < entry.unit_inputs.size()) {
    entry.unit_inputs[u] = data.unit_inputs[u];
  }
  if (u < data.source_fingerprints.size() &&
      u < entry.source_fingerprints.size()) {
    entry.source_fingerprints[u] = data.source_fingerprints[u];
  }
  if (entry.secret == data.secret && u < data.saved_source_digests.size() &&
      u < entry.source_digests.size()) {
    entry.source_digests[u] = data.saved_source_digests[u];
  }
}

void RefreshRootSurface(WarmProgramEntry& entry, const Program& program) {
  if (!entry.interface_surface_hashes.empty()) {
    if (program.interface_surfaces &&
        !program.interface_surfaces->hashes.empty()) {
      entry.interface_surface_hashes[0] = program.interface_surfaces->hashes[0];
    } else {
      entry.interface_surface_hashes[0].clear();
    }
    if (!entry.interface_fingerprints.empty()) {
      if (program.interface_surfaces &&
          !program.interface_surfaces->interface_fingerprints.empty()) {
        entry.interface_fingerprints[0] =
            program.interface_surfaces->interface_fingerprints[0];
      } else {
        entry.interface_fingerprints[0] = {};
      }
    }
  }
}

bool RefreshDirtyUnits(WarmProgramEntry& entry, const Program& program,
                       const WarmRecheck& warm, const WarmBuildData* build) {
  for (const std::size_t u : warm.dirty_units) {
    if (u >= 1 && u - 1 < entry.non_root_stamps.size()) {
      if (!daemon_capture_single_warm_stamp(*program.units[u],
                                            source_size_limit(),
                                            entry.non_root_stamps[u - 1])) {
        return false;
      }
      if (u < entry.unit_had_skipped_bodies.size() &&
          !UnitHasSkippedBody(*program.units[u])) {
        entry.unit_had_skipped_bodies[u] = 0;
      }
    }
    if (build) RefreshHashes(entry, *build, u);
  }
  if (build && warm.root_dirty) RefreshRootSurface(entry, program);
  return true;
}
}  // namespace

void StoreWarmProgram(WarmRecheck& warm, Source& source, Program& program,
                      WarmBuildData* build) {
  if (!warm.eligible || warm.key.empty() || program.units.size() <= 1 ||
      !program.phases_complete || !program.borrows_checked ||
      HasAsyncFrames(program)) {
    return;
  }
  auto entry = warm.cached ? std::move(warm.cached)
                           : std::make_unique<WarmProgramEntry>();
  entry->context_key = warm.key;
  if (warm.reused) {
    if (!RefreshDirtyUnits(*entry, program, warm, build)) return;
  } else {
    if (!daemon_capture_warm_non_root_stamps(program, source_size_limit(),
                                             entry->non_root_stamps))
      return;
    entry->unique_probes = UniqueInputProbes(program);
    entry->unit_had_skipped_bodies.assign(program.units.size(), 0);
    if (build) CaptureBuildData(*entry, program, *build);
    CaptureUnitWarnings(program, source, entry->unit_warnings,
                        entry->extra_non_root_warnings);
  }
  program.body_summaries = nullptr;
  entry->root_stubbed = false;
  entry->root_source = std::make_unique<Source>(std::move(source));
  entry->program = std::make_unique<Program>(std::move(program));
  entry->program->units[0]->source = entry->root_source.get();
  daemon_store_warm_program(std::move(entry));
}
}  // namespace crux
