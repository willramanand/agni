#include "driver/warm_store.h"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "daemon/WarmProgram.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "driver/dependencies.h"
#include "driver/warm_recheck.h"
#include "model/BodySummaries.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"

namespace Agni {
namespace {
// Async frames can point into a transient partition after code generation.
bool HasAsyncFrames(const Program& program) {
  if (program.m_PartitionMutatedAsync) {
    return true;
  }
  for (const auto& u : program.m_Units) {
    for (const auto& f : u->m_Module.m_Functions) {
      if (f.m_AsyncFunction) {
        return true;
      }
    }
  }
  return false;
}
void CaptureUnitWarnings(const Program& prog, const Source& root_src,
                         std::vector<std::vector<Diagnostic>>& out_units,
                         std::vector<Diagnostic>& out_extra) {
  const std::size_t n = prog.m_Units.size();
  out_units.assign(n, {});
  out_extra.clear();
  std::unordered_map<std::string, std::size_t> unit_order;
  unit_order.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    unit_order.emplace(prog.m_Units[i]->m_Source->m_Path, i);
  }
  for (const auto& w : root_src.m_Warnings) {
    if (!w.m_Location || w.m_Location->m_File == root_src.m_Path) {
      if (n > 0) {
        out_units[0].push_back(w);
      }
    } else {
      const auto it = unit_order.find(w.m_Location->m_File);
      if (it != unit_order.end()) {
        out_units[it->second].push_back(w);
      } else {
        out_extra.push_back(w);
      }
    }
  }
  for (std::size_t i = 1; i < n; ++i) {
    for (const auto& w : prog.m_Units[i]->m_Source->m_Warnings) {
      out_units[i].push_back(w);
    }
  }
}

void CaptureBuildData(WarmProgramEntry& entry, const Program& program,
                      WarmBuildData& data) {
  if (data.summaries) {
    for (std::size_t i = 0; i < program.m_Units.size(); ++i) {
      entry.unit_had_skipped_bodies[i] = data.summaries->Skips(i) ? 1 : 0;
    }
  }
  entry.secret = data.secret;
  if (!data.unit_inputs.empty() &&
      data.unit_inputs.size() == program.m_Units.size()) {
    entry.unit_inputs = std::move(data.unit_inputs);
  } else {
    entry.unit_inputs.clear();
  }
  entry.source_fingerprints = std::move(data.source_fingerprints);
  entry.source_digests = std::move(data.saved_source_digests);
  if (program.m_InterfaceSurfaces) {
    entry.interface_surface_hashes = program.m_InterfaceSurfaces->m_Hashes;
    entry.interface_fingerprints =
        program.m_InterfaceSurfaces->m_InterfaceFingerprints;
    entry.units_by_module = program.m_InterfaceSurfaces->m_UnitsByModule;
  }
  entry.cached_summary_reach = std::move(data.summary_reach);
  if (data.summaries && data.summaries->m_SkippedUnits > 0 &&
      !data.summaries->m_Predict.empty()) {
    auto bs = std::make_unique<BodySummaries>();
    bs->m_Predict = data.summaries->m_Predict;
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
    if (program.m_InterfaceSurfaces &&
        !program.m_InterfaceSurfaces->m_Hashes.empty()) {
      entry.interface_surface_hashes[0] = program.m_InterfaceSurfaces->m_Hashes[0];
    } else {
      entry.interface_surface_hashes[0].clear();
    }
    if (!entry.interface_fingerprints.empty()) {
      if (program.m_InterfaceSurfaces &&
          !program.m_InterfaceSurfaces->m_InterfaceFingerprints.empty()) {
        entry.interface_fingerprints[0] =
            program.m_InterfaceSurfaces->m_InterfaceFingerprints[0];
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
      if (!DaemonCaptureSingleWarmStamp(*program.m_Units[u], SourceSizeLimit(),
                                        entry.non_root_stamps[u - 1])) {
        return false;
      }
      if (u < entry.unit_had_skipped_bodies.size() &&
          !UnitHasSkippedBody(*program.m_Units[u])) {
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
  if (!warm.eligible || warm.key.empty() || program.m_Units.size() <= 1 ||
      !program.m_PhasesComplete || !program.m_BorrowsChecked ||
      HasAsyncFrames(program)) {
    return;
  }
  auto entry = warm.cached ? std::move(warm.cached)
                           : std::make_unique<WarmProgramEntry>();
  entry->context_key = warm.key;
  if (warm.reused) {
    if (!RefreshDirtyUnits(*entry, program, warm, build)) return;
  } else {
    if (!DaemonCaptureWarmNonRootStamps(program, SourceSizeLimit(),
                                        entry->non_root_stamps))
      return;
    entry->unique_probes = UniqueInputProbes(program);
    entry->unit_had_skipped_bodies.assign(program.m_Units.size(), 0);
    if (build) CaptureBuildData(*entry, program, *build);
    CaptureUnitWarnings(program, source, entry->unit_warnings,
                        entry->extra_non_root_warnings);
  }
  program.m_BodySummaries = nullptr;
  entry->root_stubbed = false;
  entry->root_source = std::make_unique<Source>(std::move(source));
  entry->program = std::make_unique<Program>(std::move(program));
  entry->program->m_Units[0]->m_Source = entry->root_source.get();
  DaemonStoreWarmProgram(std::move(entry));
}
}  // namespace Agni
