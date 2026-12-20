#include "driver/snapshot_plan.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "analysis/PassReport.hpp"
#include "backend/ir_failure.h"
#include "base/digest.h"
#include "base/file_metadata.h"
#include "base/hash.h"
#include "borrow/check.h"
#include "cache/key_file.h"
#include "cache/snapshot/package_store.h"
#include "cache/snapshot/package_surface.h"
#include "cache/snapshot/references.h"
#include "cache/snapshot/snapshot_store.h"
#include "cache/stdlib_cache.h"
#include "cache/surface_dependencies.h"
#include "diagnostics/recovery.h"
#if defined(__cpp_exceptions)
#include "diagnostics/stop.h"
#endif
#include "driver/build_identity.h"
#include "driver/file_plan.h"
#include "driver/file_request.h"
#include "driver/module_session.h"
#include "driver/noop_probe.h"
#include "driver/partition_strategy.h"
#include "driver/pinning_report.h"
#include "model/function.h"
#include "model/module.h"
#include "model/program.h"
#include "model/surface_hash.h"
#include "model/unit.h"
#include "noop.hpp"
#include "partition/codegen_units.h"
#include "platform/environment.h"
#include "platform/files.h"
#include "progress.hpp"
#include "sema/check_program.h"
#include "source/package_plan.h"
#include "source/shipped_std.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
#include "stage_timer.hpp"
#include "syntax/lexer.h"
#include "syntax/parser.h"
#include "target.hpp"
#include "transform/async_transform.h"

namespace crux {
namespace fs = std::filesystem;
namespace {
bool PackageSnapshotEnabled() {
  if (const auto val_env = TryAgniEnv("PKG_SNAPSHOT"); val_env && *val_env) {
    std::string low = **val_env;
    for (char& c : low) {
      c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    if (low == "off" || low == "0" || low == "false") {
      return false;
    }
  }
  return true;
}

std::vector<std::string> PackageOrder(const SourcePlan& plan) {
  std::vector<std::string> order;
  std::unordered_map<std::string, std::uint8_t> state;
  auto dfs = [&](auto& self, const std::string& pkg_id) -> void {
    if (pkg_id == plan.entry_package || state[pkg_id] != 0) {
      return;
    }
    const auto pit = plan.packages.find(pkg_id);
    if (pit == plan.packages.end()) {
      return;
    }
    state[pkg_id] = 1;
    std::vector<std::string> dep_ids;
    dep_ids.reserve(pit->second.dependencies.size());
    for (const auto& [_, target_id] : pit->second.dependencies) {
      dep_ids.push_back(target_id);
    }
    std::sort(dep_ids.begin(), dep_ids.end());
    dep_ids.erase(std::unique(dep_ids.begin(), dep_ids.end()), dep_ids.end());
    for (const auto& dep_id : dep_ids) {
      self(self, dep_id);
    }
    state[pkg_id] = 2;
    order.push_back(pkg_id);
  };
  for (const auto& [pkg_id, _] : plan.packages) {
    if (pkg_id != plan.entry_package) {
      dfs(dfs, pkg_id);
    }
  }
  return order;
}

bool BundleHasReplaceBit(const PackageSnapshot& snap,
                         const fs::path& canon_root) {
  for (std::size_t i = 0; i < snap.bundle.units.size(); ++i) {
    Source tmp_src;
    Module tmp_mod;
    std::vector<Span> tmp_inactive;
    StdSnapshotUnitFixups tmp_fixups;
    const fs::path full_path =
        canon_root / fs::path(snap.bundle.units[i].rel_path);
    if (!snap.bundle.DecodeUnit(i, full_path, tmp_src, tmp_mod, tmp_inactive,
                                tmp_fixups)) {
      continue;
    }
    for (const auto& f : tmp_mod.functions) {
      if (((f.public_symbol && !tmp_mod.is_pkg_only(f.name)) ||
           f.conformance_statement.has_value()) &&
          std::ranges::any_of(f.replaces_parameters,
                              [](bool b) { return b; })) {
        return true;
      }
    }
  }
  return false;
}

std::string CommonPackageContext(const FilePlan& file_plan,
                                 const BuildIdentity& build_identity,
                                 const fs::path& std_root_canon) {
  const std::string std_root_str = std_root_canon.string();

  std::string common_pkg_ctx =
      "crux-pkg-snapshot-2\n" + build_identity.compiler_identity + "\n" +
      target_description_json(*file_plan.selected) +
      "\ncpu=" + file_plan.build.resolved_cpu +
      "\nfeatures=" + file_plan.build.resolved_features +
      "\ntarget-config=" + target_config_key(file_plan.build) +
      "\nconditions=" + build_conditions_key(file_plan.build) +
      "\nerror-limit=" + std::to_string(error_limit()) + "\nprofiles=";
  for (const auto& p : file_plan.build.profiles) {
    common_pkg_ctx += p;
    common_pkg_ctx += ',';
  }
  common_pkg_ctx += "\nunsafe=" + file_plan.unsafe_checks_key +
                    "\nrelease=" + (file_plan.optimize ? "1" : "0") +
                    "\nopt=" + file_plan.option +
                    "\nremap=" + std::to_string(file_plan.remap_text.size()) +
                    ':' + file_plan.remap_text + "\nborrow-work-scale=" +
                    std::to_string(build_identity.request.borrow_work_scale) +
                    "\nstd_root=" + std::to_string(std_root_str.size()) + ':' +
                    std_root_str;
  for (const auto* name :
       {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT",
        "AGNI_INTERNAL_EMBED_LIMIT", "AGNI_INTERNAL_LINK_RSP_THRESHOLD",
        "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT", "AGNI_INTERNAL_STACK_SIZE",
        "AGNI_INTERNAL_STACK_THREAD", "AGNI_INTERNAL_VENDOR_LINKS",
        "AGNI_INTERNAL_VENDOR_ROOT", "AGNI_INTERNAL_BORROW_SMALL"}) {
    const auto val_env = TryEnvironmentValue(name);
    const std::string val =
        (val_env && *val_env) ? **val_env : std::string("\x01unset");
    common_pkg_ctx += '\n' + std::to_string(val.size()) + ':' + val;
  }

  return common_pkg_ctx;
}
std::string PackageContext(const std::string& common_pkg_ctx,
                           std::string_view pkg_id,
                           const CompilerPackage& pkg) {
  std::string ctx = common_pkg_ctx;
  ctx += "\npkg_id=";
  ctx += pkg_id;
  ctx += "\npkg_features=";
  for (const auto& f : pkg.features) {
    ctx += f;
    ctx += ',';
  }
  ctx += "\npkg_declared=";
  for (const auto& f : pkg.declared_features) {
    ctx += f;
    ctx += ',';
  }
  ctx += "\npkg_deps=";
  for (const auto& [alias, target_id] : pkg.dependencies) {
    ctx += alias;
    ctx += '=';
    ctx += target_id;
    ctx += ',';
  }
  return ctx;
}
}  // namespace

std::string StdSummaryContext(const FileRequest& file_request,
                              const FilePlan& file_plan,
                              const BuildIdentity& build_identity) {
  std::string ctx =
      "crux-std-summary-ctx-6\n" + build_identity.compiler_identity +
      "\nbackend=" + file_plan.backend_key +
      "\nllvm=" + std::to_string(build_identity.llvm_identity.size()) + ':' +
      build_identity.llvm_identity + "\n" +
      target_description_json(*file_plan.selected) +
      "\ncpu=" + file_plan.build.resolved_cpu +
      "\nfeatures=" + file_plan.build.resolved_features +
      "\ntarget-config=" + target_config_key(file_plan.build) +
      "\nconditions=" + build_conditions_key(file_plan.build) +
      "\nerror-limit=" + std::to_string(error_limit()) +
      "\ncommand=" + file_request.command +
      (file_request.test_build ? " test" : "") +
      (file_request.bench_build ? " bench" : "") + "\nprofiles=";
  for (const auto& p : file_plan.build.profiles) {
    ctx += p;
    ctx += ',';
  }
  ctx += "\nsanitize=" + file_plan.sanitize_key +
         "\nunsafe=" + file_plan.unsafe_checks_key +
         "\nrelease=" + (file_plan.optimize ? O2CgusName(GetO2Cgus()) : "0") +
         "\nopt=" + file_plan.option +
         (file_plan.lto_key.empty() ? std::string()
                                    : "\nlto=" + file_plan.lto_key) +
         "\ndebug=" + file_plan.debug_name +
         "\nremap=" + std::to_string(file_plan.remap_text.size()) + ':' +
         file_plan.remap_text +
         "\ntrace=" + (file_request.trace_resources ? "1" : "0") +
         "\ninstances=" +
         (GetInstancePlacement() == InstancePlacement::kOwned ? "owned"
                                                              : "copies") +
         "\nborrow-work-scale=" +
         std::to_string(build_identity.request.borrow_work_scale);
  for (const auto* name :
       {"AGNI_INTERNAL_SOURCE_LIMIT", "AGNI_INTERNAL_METADATA_LIMIT",
        "AGNI_INTERNAL_EMBED_LIMIT", "AGNI_INTERNAL_LINK_RSP_THRESHOLD",
        "AGNI_INTERNAL_MANIFEST_ENTRY_LIMIT", "AGNI_INTERNAL_STACK_SIZE",
        "AGNI_INTERNAL_STACK_THREAD", "AGNI_INTERNAL_VENDOR_LINKS",
        "AGNI_INTERNAL_VENDOR_ROOT", "AGNI_INTERNAL_BORROW_SMALL"}) {
    const auto val_env = TryEnvironmentValue(name);
    const std::string val =
        (val_env && *val_env) ? **val_env : std::string("\x01unset");
    ctx += '\n' + std::to_string(val.size()) + ':' + val;
  }
  return ctx;
}
void SnapshotPlan::EnsureStdCache(const FileRequest& file_request,
                                  const Digest& sec) {
  if (!std_cache) {
    std_cache.emplace(ResolveStdlibCacheDir(file_request.no_incremental, false),
                      sec);
  }
}
SnapshotPlan::SnapshotPlan() : std_root_canon(shipped_std_root()) {}

std::expected<void, std::string> SnapshotPlan::Load(
    const FileRequest& file_request, const FilePlan& file_plan,
    const BuildIdentity& build_identity, NoopProbe& input_probe,
    Timings& timings, SnapshotOptions options) {
  // Phase 8A: binary precompiled checked-stdlib snapshot (`std.cxmod`) inside
  // `AGNI_STD_CACHE` (eliminates redundant stdlib parse, check, and
  // borrow-check on cold and direct non-daemon builds).
  std_snapshot_want =
      !options.warm && StdSnapshotEnabled() && !file_request.no_incremental &&
      !options.retry && !options.syntax_failed &&
      options.fault == IrFault::None && file_request.layout_path.empty() &&
      !file_request.lint_check && !file_request.doc_check &&
      !file_request.check_conventions && !file_request.doc_command &&
      [&] {
        const auto env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !env || !*env;
      }();
  if (std_snapshot_want && !std_root_canon.empty()) {
    Digest sec;
    if (input_probe.secret_value) {
      sec = *input_probe.secret_value;
    } else {
      auto loaded = LoadOrCreateCacheSecret();
      if (!loaded) {
        return std::unexpected(loaded.error());
      }
      sec = *loaded;
    }
    input_probe.secret_value = sec;
    EnsureStdCache(file_request, sec);
    const std::string std_ctx_str =
        StdSummaryContext(file_request, file_plan, build_identity);
    std_ctx_key = StdlibCache::SummaryContextKey(sec, std_ctx_str);
    std_snap_ctx_digest = StdSnapshotContextDigest(std_ctx_str, std_root_canon);
    // Key `.cxmod` filename by `std_snap_ctx_digest` (which binds
    // `std_root_canon`) so distinct worktrees sharing `AGNI_STD_CACHE` never
    // overwrite each other's snapshot.
    std_snap_key = StdlibCache::SummaryContextKey(
        sec, std::string_view(
                 reinterpret_cast<const char*>(std_snap_ctx_digest.data()),
                 kHashSize));
    if (std_cache && std_cache->Enabled()) {
      // The main loader starts later. Include this lookup in its total too.
      StageScope load_scope("load_modules");
      timings.measure("load_modules.std_snapshot", [&] {
        std_snapshot =
            std_cache->LoadSnapshot(std_snap_key, std_snap_ctx_digest);
      });
    }
  }
  // L4.9 Part 2: Per-package `.cxpkgmod` snapshot loading & pre-checking in
  // topological dependency DAG order under `<cache_root>/packages/`.
  std::unordered_map<std::string, Digest> pkg_surface_keys;
  const bool pkg_snapshot_want =
      file_plan.source_plan && file_plan.source_plan->packages.size() > 1 &&
      PackageSnapshotEnabled() && file_request.std_root.empty() &&
      !std_root_canon.empty() && !options.warm &&
      !file_request.no_incremental && !options.retry &&
      !options.syntax_failed && options.fault == IrFault::None &&
      file_request.layout_path.empty() && !file_request.lint_check &&
      !file_request.doc_check && !file_request.check_conventions &&
      !file_request.doc_command && file_request.panic_gate.entries.empty() &&
      file_request.panic_gate.allowlist_path.empty() &&
      file_request.test_modules_path.empty() &&
      [&] {
        const auto env = TryEnvironmentValue("AGNI_INTERNAL_BORROW_FACTS");
        return !env || !*env;
      }();
  if (pkg_snapshot_want) {
    StageScope load_scope("load_modules");
    std::optional<std::string> secret_error;
    timings.measure("load_modules.pkg_snapshot", [&] {
      Digest sec;
      if (input_probe.secret_value) {
        sec = *input_probe.secret_value;
      } else {
        auto loaded = LoadOrCreateCacheSecret();
        if (!loaded) {
          secret_error = loaded.error();
          return;
        }
        sec = *loaded;
      }
      input_probe.secret_value = sec;
      std::error_code pkg_dir_ec;
      const fs::path pkg_cache_dir =
          fs::absolute(file_request.cache_root / "packages", pkg_dir_ec);
      if (pkg_dir_ec) {
        return;
      }
      pkg_topo_order = PackageOrder(*file_plan.source_plan);
      const std::int64_t now_ns = StdSnapshotNowNs();
      std::unordered_map<std::string, Digest> verified_package_std;
      const auto common_pkg_ctx =
          CommonPackageContext(file_plan, build_identity, std_root_canon);
      for (const auto& dep_id : pkg_topo_order) {
        const auto pit = file_plan.source_plan->packages.find(dep_id);
        if (pit == file_plan.source_plan->packages.end() ||
            pit->second.entry.empty()) {
          continue;
        }
        const CompilerPackage& dep_pkg = pit->second;
        std::error_code rec;
        const fs::path dep_canon_root = fs::weakly_canonical(dep_pkg.root, rec);
        if (rec || dep_canon_root.empty() ||
            !fs::is_directory(dep_canon_root, rec)) {
          continue;
        }
        pkg_roots[dep_id] = dep_canon_root;

        const std::string pkg_ctx =
            PackageContext(common_pkg_ctx, dep_id, dep_pkg);
        const Digest base_ctx_digest =
            PackageSnapshotContextDigest(pkg_ctx, dep_id, dep_canon_root, {});
        pkg_surface_keys[dep_id] = base_ctx_digest;
        const Digest slot_key = StdlibCache::SummaryContextKey(
            sec, std::string_view(
                     reinterpret_cast<const char*>(base_ctx_digest.data()),
                     kHashSize));
        const std::string slot_filename = ToHex(slot_key) + ".cxpkgmod";
        const fs::path slot_path = pkg_cache_dir / slot_filename;

        bool hit_ok = false;
        if (auto snap =
                ReadPackageSnapshot(sec, dep_id, base_ctx_digest, slot_path);
            snap && !snap->bundle.units.empty() &&
            PackageSnapshotDepsMatch(snap->upstream_deps,
                                     pkg_upstream_states) &&
            PackageInputsFresh(*snap, std_root_canon, dep_canon_root, now_ns,
                               verified_package_std)) {
          bool files_fresh = true;
          for (const auto& u_idx : snap->bundle.units) {
            const fs::path u_path = dep_canon_root / fs::path(u_idx.rel_path);
            FileStatMeta dummy{};
            if (!VerifyStdSnapshotUnitFresh(u_idx, u_path, now_ns, dummy)) {
              files_fresh = false;
              break;
            }
          }
          if (files_fresh) {
            const bool rep_bit = BundleHasReplaceBit(*snap, dep_canon_root);
            pkg_upstream_states[dep_id] = {snap->package_surface, rep_bit};
            auto [it, _] =
                loaded_pkg_snapshots.insert_or_assign(dep_id, std::move(*snap));
            active_pkg_snapshots[dep_id] = &it->second;
            ++timings.counters.pkg_snapshot_hits;
            hit_ok = true;
          }
        }
        if (hit_ok) {
          continue;
        }

        ++timings.counters.pkg_snapshot_misses;
        const fs::path dep_entry_canon =
            fs::weakly_canonical(dep_pkg.entry, rec);
        if (rec || dep_entry_canon.empty()) {
          continue;
        }
        const auto dep_read = ReadBounded(dep_entry_canon, source_size_limit());
        if (dep_read.status != BoundedRead::kOk) {
          continue;
        }

        SourcePlan dep_plan;
        dep_plan.entry_package = dep_id;
        dep_plan.profiles = file_plan.source_plan->profiles;
        dep_plan.packages = file_plan.source_plan->packages;

        Source dep_source{dep_entry_canon.string(), dep_read.text, {}};
        ClearThreadBail();
#if defined(__cpp_exceptions)
        // Wave R6g-final: auto-eliminated under -fno-exceptions.
        try {
#endif
          if (!dep_source.try_validate()) {
            continue;
          }
          auto dep_tokens = Lex(dep_source);
          if (HasThreadBail() || !dep_source.diagnostics.empty()) {
            ClearThreadBail();
            continue;
          }
          auto dep_mod = Parse(dep_source, dep_tokens);
          if (HasThreadBail() || !dep_source.diagnostics.empty()) {
            ClearThreadBail();
            continue;
          }
          Program dep_program = LoadProgramWithPkgSnapshots(
              dep_source, std::move(dep_mod), dep_pkg.source_root, &dep_plan,
              file_plan.build, nullptr, std_snapshot ? &*std_snapshot : nullptr,
              &active_pkg_snapshots, &pkg_roots, false, dep_pkg.label);
          if (HasThreadBail() || !dep_source.diagnostics.empty()) {
            ClearThreadBail();
            continue;
          }
          bool dep_hydrate_ok = true;
          if (std_snapshot) {
            const bool any_std =
                std::ranges::any_of(dep_program.units, [](const auto& u) {
                  return u && u->shipped_std && u->snapshot_hydrated;
                });
            const std::size_t std_h =
                HydrateStdSnapshotProgram(dep_program, *std_snapshot);
            if (any_std && std_h == 0) {
              dep_hydrate_ok = false;
            }
          }
          if (dep_hydrate_ok) {
            for (const auto& up_id : pkg_topo_order) {
              if (up_id == dep_id) {
                break;
              }
              const auto snap_it = active_pkg_snapshots.find(up_id);
              if (snap_it == active_pkg_snapshots.end()) {
                continue;
              }
              const bool any_up =
                  std::ranges::any_of(dep_program.units, [&](const auto& u) {
                    return u && !u->shipped_std && u->package_id == up_id &&
                           u->snapshot_hydrated;
                  });
              if (any_up) {
                const std::size_t up_h = HydratePackageSnapshotProgram(
                    dep_program, *snap_it->second, pkg_upstream_states, true);
                if (up_h == 0) {
                  dep_hydrate_ok = false;
                  break;
                }
              }
            }
          }
          if (!dep_hydrate_ok) {
            dep_source.diagnostics.clear();
            dep_source.warnings.clear();
            auto fresh_tokens = Lex(dep_source);
            if (HasThreadBail() || !dep_source.diagnostics.empty()) {
              ClearThreadBail();
              continue;
            }
            auto fresh_mod = Parse(dep_source, fresh_tokens);
            if (HasThreadBail() || !dep_source.diagnostics.empty()) {
              ClearThreadBail();
              continue;
            }
            dep_program = LoadProgramWithPkgSnapshots(
                dep_source, std::move(fresh_mod), dep_pkg.source_root,
                &dep_plan, file_plan.build, nullptr, nullptr, nullptr, nullptr,
                false, dep_pkg.label);
            if (HasThreadBail() || !dep_source.diagnostics.empty()) {
              ClearThreadBail();
              continue;
            }
          }
          dep_program.library_build = true;
          const auto report = progress::CurrentPassReport();
          check_package_for_snapshot(dep_program, &report);
          if (HasThreadBail()) {
            ClearThreadBail();
            continue;
          }
          check_borrows(dep_program, timings.counters.borrow_work, false,
                        nullptr, &report);
          if (HasThreadBail()) {
            ClearThreadBail();
            continue;
          }
          ReportPinning(dep_program, dep_source, PinningFailure::kCollect);
          async_transform(dep_program, false, report.m_Work);
          if (HasThreadBail()) {
            ClearThreadBail();
            continue;
          }
          bool dep_units_clean =
              dep_program.phases_complete && dep_program.borrows_checked &&
              dep_source.diagnostics.empty() && dep_source.warnings.empty();
          for (const auto& u : dep_program.units) {
            if (!u || !u->source || !u->source->diagnostics.empty() ||
                !u->source->warnings.empty()) {
              dep_units_clean = false;
              break;
            }
          }
          if (!dep_units_clean) {
            continue;
          }
          // Opportunistically publish std.cxmod after checking the first leaf
          // package so subsequent packages in the same build reuse stdlib
          // instantly.
          if (!std_snapshot && std_snapshot_want && !std_root_canon.empty() &&
              std_cache && std_cache->Enabled()) {
            std_cache->PublishSnapshot(std_snap_key, std_snap_ctx_digest,
                                       dep_program, std_root_canon);
            std_snapshot =
                std_cache->LoadSnapshot(std_snap_key, std_snap_ctx_digest);
          }
          const SplitSurfaceHash surf =
              ComputePackageSplitSurface(dep_program, dep_id);
          const bool rep_bit = PackageHasReplaceBit(dep_program, dep_id);
          const auto deps = ComputePackageSnapshotDeps(
              dep_program, dep_id, pkg_upstream_states, pkg_surface_keys);
          if (!deps) {
            continue;
          }
          if (auto bytes = SerializePackageSnapshot(sec, base_ctx_digest,
                                                    dep_id, dep_canon_root,
                                                    surf, *deps, dep_program)) {
            timings.measure("pkg_snapshot_write", [&] {
              return WritePackageSnapshot(pkg_cache_dir, slot_filename, *bytes);
            });
            if (auto parsed = ParsePackageSnapshot(sec, dep_id, base_ctx_digest,
                                                   std::move(*bytes))) {
              pkg_upstream_states[dep_id] = {surf, rep_bit};
              auto [it, _] = loaded_pkg_snapshots.insert_or_assign(
                  dep_id, std::move(*parsed));
              active_pkg_snapshots[dep_id] = &it->second;
            }
          }
#if defined(__cpp_exceptions)
        } catch (const Stop&) {
          ClearThreadBail();
          continue;
        }
#endif
      }
    });
    ClearThreadBail();
    if (secret_error) {
      return std::unexpected(*secret_error);
    }
  }
  return {};
}
}  // namespace crux
