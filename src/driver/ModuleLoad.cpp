#include "driver/ModuleLoad.hpp"

#include <algorithm>
#include <cstddef>
#include <iostream>
#include <string>
#include <utility>

#include "cache/snapshot/PackageStore.hpp"
#include "cache/snapshot/SnapshotStore.hpp"
#include "cache/StdlibCache.hpp"
#include "daemon/WarmProgram.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "driver/ModuleSession.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/WarmRecheck.hpp"
#include "model/BodySummaries.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "noop.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace Agni {
void AppendTestImports(const FilePlan& file_plan, Module& module) {
  // L3: a root-package module nothing imports still has its tests run; the
  // entry gets a synthetic import of each (the editor workspace entry does the
  // same).
  for (std::size_t i = 0; i < file_plan.test_modules.size(); ++i) {
    Import import;
    import.m_Path = file_plan.test_modules[i];
    import.m_Alias = "__crux_t" + std::to_string(i);
    module.m_Imports.push_back(std::move(import));
  }
}
void ModuleLoad::Load(FileSession& session, const FilePlan& file_plan,
                      Module& module, WarmRecheck& warm,
                      SnapshotPlan& snapshots, BodySummaries* summaries,
                      Program& program, bool syntax_failed) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& timings = session.timings;
  auto& models = session.models;
  decl_only_std = file_request.command == "check" && !file_request.doc_check &&
                  !file_request.doc_command &&
                  !file_request.check_conventions && !file_request.lint_check &&
                  file_request.std_root.empty() &&
                  file_request.layout_path.empty() &&
                  file_request.panic_gate.entries.empty() &&
                  file_request.panic_gate.allowlist_path.empty();
  if (warm.reused) {
    timings.counters.daemon_program_hit = 1;
    program = std::move(*warm.cached->m_Program);
  } else {
    program = timings.measure("load_modules", [&] {
      if (models) {
        return models->Load(source, std::move(module), file_request.module_root,
                            file_plan.build);
      }
      Program loaded = LoadProgramWithPkgSnapshots(
          source, std::move(module), file_request.module_root,
          file_plan.source_plan ? &*file_plan.source_plan : nullptr,
          file_plan.build, summaries,
          snapshots.std_snapshot ? &*snapshots.std_snapshot : nullptr,
          snapshots.active_pkg_snapshots.empty()
              ? nullptr
              : &snapshots.active_pkg_snapshots,
          snapshots.pkg_roots.empty() ? nullptr : &snapshots.pkg_roots,
          decl_only_std);
      if (HasThreadBail()) {
        return loaded;
      }
      bool std_hydrate_failed = false;
      if (snapshots.std_snapshot) {
        const bool any_attempted =
            std::ranges::any_of(loaded.m_Units, [](const auto& u) {
              return u && u->m_ShippedStd && u->m_SnapshotHydrated;
            });
        {
          StageScope hydrate_scope("load_modules.std_hydrate");
          std_hydrated_units =
              HydrateStdSnapshotProgram(loaded, *snapshots.std_snapshot);
        }
        if (any_attempted && std_hydrated_units == 0) {
          std_hydrate_failed = true;
        } else if (std_hydrated_units > 0) {
          timings.counters.std_snapshot_hit = 1;
        }
      }
      bool pkg_hydrate_failed = false;
      if (!std_hydrate_failed && !snapshots.active_pkg_snapshots.empty()) {
        StageScope hydrate_scope("load_modules.pkg_hydrate");
        for (const auto& dep_id : snapshots.pkg_topo_order) {
          const auto sit = snapshots.active_pkg_snapshots.find(dep_id);
          if (sit == snapshots.active_pkg_snapshots.end()) {
            continue;
          }
          const bool any_pkg =
              std::ranges::any_of(loaded.m_Units, [&](const auto& u) {
                return u && !u->m_ShippedStd && u->m_PackageId == dep_id &&
                       u->m_SnapshotHydrated;
              });
          if (!any_pkg) {
            continue;
          }
          const std::size_t hydrated_n = HydratePackageSnapshotProgram(
              loaded, *sit->second, snapshots.pkg_upstream_states, true);
          if (hydrated_n == 0) {
            pkg_hydrate_failed = true;
            break;
          }
          pkg_hydrated_units += hydrated_n;
        }
      }
      if (std_hydrate_failed || pkg_hydrate_failed) {
        if (summaries) {
          summaries->ClearSourceKeys();
        }
        if (std_hydrate_failed) {
          snapshots.std_snapshot.reset();
          std_hydrated_units = 0;
          timings.counters.std_snapshot_hit = 0;
        }
        // Reset package hydration on fallback too so no unit retains unapplied
        // fixups.
        snapshots.active_pkg_snapshots.clear();
        pkg_hydrated_units = 0;
        auto fresh_tokens = Lex(source);
        if (HasThreadBail()) {
          return loaded;
        }
        auto fresh_root = Parse(source, fresh_tokens);
        if (HasThreadBail()) {
          return loaded;
        }
        AppendTestImports(file_plan, fresh_root);
        loaded = LoadProgramWithPkgSnapshots(
            source, std::move(fresh_root), file_request.module_root,
            file_plan.source_plan ? &*file_plan.source_plan : nullptr,
            file_plan.build, summaries,
            snapshots.std_snapshot ? &*snapshots.std_snapshot : nullptr,
            nullptr, nullptr, decl_only_std);
        if (HasThreadBail()) {
          return loaded;
        }
        if (snapshots.std_snapshot && !std_hydrate_failed) {
          std_hydrated_units =
              HydrateStdSnapshotProgram(loaded, *snapshots.std_snapshot);
          if (std_hydrated_units > 0) {
            timings.counters.std_snapshot_hit = 1;
          }
        }
      }
      timings.counters.pkg_snapshot_hydrated_modules = pkg_hydrated_units;
      return loaded;
    });
    if (HasThreadBail() || (models && !source.m_Diagnostics.empty())) {
      return;
    }
    if (file_request.explain_cache && snapshots.std_snapshot_want &&
        snapshots.std_cache && snapshots.std_cache->Enabled()) {
      const progress::Hold quiet;
      if (std_hydrated_units > 0) {
        std::cerr << "[cache] std snapshot hit: " << std_hydrated_units
                  << " stdlib units hydrated\n";
      } else {
        std::cerr << "[cache] std snapshot miss\n";
      }
    }
    if (summaries) {
      summaries->Begin(program);
      program.m_BodySummaries = summaries;
    }
    session.checks[session.active] = syntax_failed ? "failed" : "passed";
  }
}
void ModuleLoad::ReloadFromSource(FileSession& session,
                                  const FilePlan& file_plan,
                                  SnapshotPlan& snapshots,
                                  BodySummaries* summaries, Program& program) {
  const auto& file_request = session.file_request;
  auto& source = session.source;
  auto& timings = session.timings;
  source.m_Diagnostics.clear();
  source.m_Warnings.clear();
  std_hydrated_units = 0;
  pkg_hydrated_units = 0;
  timings.counters.pkg_snapshot_hydrated_modules = 0;
  timings.counters.std_snapshot_hit = 0;
  snapshots.std_snapshot.reset();
  snapshots.active_pkg_snapshots.clear();
  if (summaries) {
    summaries->ClearSourceKeys();
  }
  ClearThreadBail();
  auto fresh_tokens = Lex(source);
  if (HasThreadBail()) {
    return;
  }
  auto fresh_root = Parse(source, fresh_tokens);
  if (HasThreadBail()) {
    return;
  }
  AppendTestImports(file_plan, fresh_root);
  program = timings.measure("load_modules", [&] {
    return LoadProgram(
        source, std::move(fresh_root), file_request.module_root,
        file_plan.source_plan ? &*file_plan.source_plan : nullptr,
        file_plan.build, summaries, nullptr, decl_only_std);
  });
  if (HasThreadBail()) {
    return;
  }
  if (summaries) {
    summaries->Begin(program);
    program.m_BodySummaries = summaries;
  }
  program.m_LibraryBuild = file_plan.library;
}
}  // namespace Agni
