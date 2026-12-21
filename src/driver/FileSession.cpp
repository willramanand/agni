#include "driver/FileSession.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "analysis/Recheck.hpp"
#include "base/concurrency/WorkerLimits.hpp"
#include "base/Digest.hpp"
#include "base/Hash.hpp"
#include "ffi/CHeader.hpp"
#include "cache/CguKeys.hpp"
#include "cache/Manifest.hpp"
#include "cache/Products.hpp"
#include "cache/StdlibCache.hpp"
#include "daemon.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/ArtifactPublication.hpp"
#include "driver/ArtifactValidation.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/BuildMetadata.hpp"
#include "driver/CacheState.hpp"
#include "driver/CguArtifacts.hpp"
#include "driver/CheckedActions.hpp"
#include "driver/Dependencies.hpp"
#include "driver/EmitBatch.hpp"
#include "driver/EmitUnit.hpp"
#include "driver/FileCheck.hpp"
#include "driver/FileExport.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/IdentityRecord.hpp"
#include "driver/InputPublication.hpp"
#include "driver/IrFaultPlan.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/LinkInputs.hpp"
#include "driver/LinkPublication.hpp"
#include "driver/LinkRuntime.hpp"
#include "driver/LinkStaging.hpp"
#include "driver/ModuleLoad.hpp"
#include "driver/NativeCommand.hpp"
#include "driver/NoopProbe.hpp"
#include "driver/ObjectBuild.hpp"
#include "driver/OutputGuard.hpp"
#include "driver/OutputPlan.hpp"
#include "driver/PartitionInputs.hpp"
#include "driver/SharedDependencies.hpp"
#include "driver/SnapshotPlan.hpp"
#include "driver/SummaryPlan.hpp"
#include "driver/SummaryRetry.hpp"
#include "driver/WarmRecheck.hpp"
#include "driver/WarmStore.hpp"
#include "ir/DataLayout.hpp"
#include "link/VendorNotices.hpp"
#include "lowering/api/Emit.hpp"
#include "lowering/api/ErrorTraces.hpp"
#include "model/BodySummaries.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "partition/Partition.hpp"
#include "partition/Reachability.hpp"
#include "platform/FileLock.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "platform/VendorCatalog.hpp"
#include "progress.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "stage_timer.hpp"
#include "support/ToolName.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "target.hpp"
#include "work_counts.hpp"

// Sanitized builds (clang __has_feature, gcc __SANITIZE_*) exit through the
// normal return path.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define CRUX_NO_FAST_EXIT 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define CRUX_NO_FAST_EXIT 1
#endif
#endif
#ifndef CRUX_NO_FAST_EXIT
#define CRUX_NO_FAST_EXIT 0
#endif

namespace Agni {
namespace fs = std::filesystem;
std::expected<int, SummaryStale> FileSession::Execute(FileAttempt attempt) {
  const auto fail = [&](std::string code, std::string message) -> int {
    ::Agni::RecordFailure(source,
                          Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return 1;
  };
  const bool retry = attempt == FileAttempt::kWithoutSummaries;
  const auto& exporter = file_request.file_export.exporter;
  CHeader library_header;
  FilePlan file_plan(file_request, source);
  if (!file_plan.ok) {
    return 1;
  }
  const IrFaultPlan fault_plan;
  const auto fault = fault_plan.Mode();
  BuildIdentity build_identity(file_request, file_plan, source,
                               Agni::kCompilerBuildId);
  if (!build_identity.ok) {
    return 1;
  }
  const auto slot_for = [&](const fs::path& destination) {
    return cache_slot(source.m_Path, destination, file_plan.option,
                      file_request.trace_resources, file_plan.sanitize_key,
                      file_plan.lto_key);
  };
  std::optional<FileLock> output_lock;
  auto initial_slot = slot_for(build_identity.request.requested_output);
  const auto input_manifest_file = noop_manifest_file(build_identity.request);
  NoopProbe input_probe(file_request, build_identity.request, timings, fault);
  // Policy edits never invalidate native products. Validate before returning a
  // cached build.
  if (input_probe.hit && !file_request.strict_build) {
    return ReuseOutput(*this, build_identity.request, *input_probe.hit);
  }
  const WorkScope work_scope(
      file_request.timings_path.empty() ? nullptr : &timings.counters.work);
  file_plan.ResolveNativeCpu();
  auto entry = timings.measure("read", [&] {
    return input_probe.entry_read
               ? std::move(*input_probe.entry_read)
               : ReadBounded(file_request.input, SourceSizeLimit());
  });
  if (entry.m_Status == BoundedRead::Status::TooLarge) {
    return fail("E0002", "source exceeds " + SourceSizeLimitText());
  }
  if (entry.m_Status == BoundedRead::Status::NotRegular) {
    return fail("E0005", "source input must be a regular file");
  }
  if (entry.m_Status != BoundedRead::Status::Ok) {
    return fail("E9000", "cannot read " + file_request.input.string());
  }
  source.m_Text = std::move(entry.m_Text);
  active = "syntax";
  bool source_valid = false;
  auto tokens = timings.measure("lex", [&] {
    source_valid = source.TryValidate();
    return source_valid ? Lex(source) : std::vector<Token>{};
  });
  if (!source_valid || HasThreadBail()) {
    return 1;
  }
  auto module = timings.measure("parse", [&] { return Parse(source, tokens); });
  if (HasThreadBail()) {
    return 1;
  }
  // Recovered syntax errors: what parsed still loads and type-checks (D203,
  // D227).
  const bool syntax_failed = !source.m_Diagnostics.empty();
  if (file_plan.source_plan) {
    RegisterPackageNames(
        *file_plan.source_plan);  // D237: the CLI holds one plan
  }
  AppendTestImports(file_plan, module);
  const bool is_exec = file_request.command != "check" &&
                       !file_request.test_build && !file_request.bench_build &&
                       !file_plan.library;
  auto warm = TryWarmRecheck(*this, file_plan, build_identity, module,
                             {is_exec, retry, syntax_failed, fault});
  if (HasThreadBail() || (!source.m_Diagnostics.empty() && !syntax_failed)) {
    return 1;
  }
  SnapshotPlan snapshots;
  if (auto loaded_snaps = snapshots.Load(
          file_request, file_plan, build_identity, input_probe, timings,
          {warm.reused, retry, syntax_failed, fault});
      !loaded_snaps) {
    return fail("E9000", loaded_snaps.error());
  }
  SummaryPlan summary_plan(file_request.cache_root, std::move(initial_slot));
  const auto& request_slot = summary_plan.request_slot;
  if (auto read_sum =
          summary_plan.Read(file_request, file_plan, build_identity,
                            input_probe, snapshots, timings,
                            {warm.reused, retry, fault});
      !read_sum) {
    return fail("E9000", read_sum.error());
  }
  auto& summaries = summary_plan.bodies;
  if (!file_request.file_export.selector.empty()) {
    models = exporter.open(source, file_request.file_export.selector);
    if (!models || !source.m_Diagnostics.empty()) {
      return 1;
    }
  }
  Program program;
  ModuleLoad modules;
  modules.Load(*this, file_plan, module, warm, snapshots,
               summaries ? &*summaries : nullptr, program, syntax_failed);
  if (HasThreadBail() || (models && !source.m_Diagnostics.empty())) {
    return 1;
  }
  OutputGuard output_guard(file_request, file_plan.source_plan.get(), program);
  if (!file_request.timings_path.empty() &&
      output_guard.Protects(file_request.timings_path)) {
    return fail("E0005", "timings must not overwrite an input source");
  }
  if (!file_request.emit_deps_path.empty() &&
      output_guard.Protects(file_request.emit_deps_path)) {
    return fail("E0005", "depfile must not overwrite an input source");
  }
  if (!file_request.layout_path.empty() &&
      output_guard.Protects(file_request.layout_path)) {
    return fail("E0005", "layout report must not overwrite an input source");
  }
  if (!warm.reused) {
    auto checked = CheckFileProgram(
        *this, file_plan, modules, snapshots, program,
        summaries ? &*summaries : nullptr, {is_exec, syntax_failed});
    if (!checked) {
      return std::unexpected(checked.error());
    }
    if (HasThreadBail() || !source.m_Diagnostics.empty()) {
      return 1;
    }
    library_header = std::move(*checked);
  }
  auto action = RunCheckedActions(*this, file_plan, program, build_identity,
                                  input_probe, output_guard, warm,
                                  summaries ? &*summaries : nullptr);
  if (!action) {
    return std::unexpected(action.error());
  }
  if (*action) {
    return **action;
  }
  checks["code_generation"] = "not_run";
  checks["link"] = "not_run";
  if (!PrepareBuildOutput(*this, file_plan, build_identity, program,
                          output_guard)) {
    return 1;
  }
  if (file_request.emit_obj) {
    return EmitObjects(*this, file_plan, program,
                       summaries ? &*summaries : nullptr);
  }
  // Concurrency protocol: every build writing `output` holds that output's lock
  // while it validates, builds and publishes, so its per-output cache
  // directories are never shared with a concurrent writer. The output lock
  // lives beside the output, not under the cache root: builds with different
  // --cache-root values (or working directories) that write the same output
  // must still serialize. crux-cache-5 (P1c 14b): the slot holds the CGU
  // manifest (D40), metadata.json, ir/ and staging; objects live in the shared
  // store `objects/`. Slots of crux-cache-4 (one whole-program key, cgu-<i>.o
  // per slot) are orphaned by the new name.
  const auto slot = slot_for(file_request.output);
  if (const auto links_ok =
          try_check_cache_links(file_request.cache_root, slot);
      !links_ok) {
    return fail("E9000", links_ok.error());
  }
  auto abs_path = [](const fs::path& p) {
    std::error_code ec;
    const auto abs = fs::absolute(p, ec);
    return ec ? p : abs;
  };
  auto lock = FileLock::TryAcquire(
      abs_path(file_request.output).parent_path() /
      ("." + file_request.output.filename().string() + (".agni-lock")));
  if (!lock) {
    return fail("E9000", lock.error());
  }
  output_lock.emplace(std::move(*lock));
  auto cache = abs_path(file_request.cache_root / slot);
  std::error_code dir_ec;
  fs::create_directories(cache, dir_ec);
  if (dir_ec) {
    return fail("E9000", "cannot create cache directory " + cache.string() +
                             ": " + dir_ec.message());
  }
  const auto object_directory = abs_path(file_request.cache_root / "objects");
  fs::create_directories(object_directory, dir_ec);
  if (dir_ec) {
    return fail("E9000", "cannot create object cache directory " +
                             object_directory.string() + ": " +
                             dir_ec.message());
  }
  PartitionInputs inputs;
  auto prepared_cgus =
      inputs.Prepare(file_request, file_plan, program, input_probe, warm,
                     snapshots, summary_plan, timings);
  if (!prepared_cgus) {
    if (prepared_cgus.error().m_Kind == ReachabilityError::Kind::SummaryStale) {
      return std::unexpected(SummaryStale{});
    }
    return fail("E9000", prepared_cgus.error().m_Message);
  }
  if (!source.m_Diagnostics.empty()) {
    return 1;
  }
  const auto cgus = std::move(*prepared_cgus);
  const size_t cgu_count = cgus.m_Cgus.size();
  // Per-run scratch space: everything is produced here (or beside the output)
  // and renamed into place, so an interrupted build leaves no partially written
  // artifact behind.
  std::optional<ScratchDirectory> staging_scope;
  staging_scope.emplace(cache / "staging");
  if (staging_scope->error) {
    return fail("E9000", *staging_scope->error);
  }
  const auto& staging = *staging_scope;
  const bool use_store = fault == IrFault::None && !file_request.emit_llvm;
  auto cache_secret =
      CacheState::ResolveSecret(file_request, input_probe, snapshots, use_store);
  if (!cache_secret) {
    return fail("E9000", cache_secret.error());
  }
  CacheState cache_state(file_request, fault, *cache_secret, cache,
                         object_directory);
  CguArtifacts artifacts(cgu_count, cgus.m_CrossUnitInline);
  // Reached extern C declarations' vendored and system link libraries (L5.1b,
  // D-C35): vendored archives linked on a miss; on a hit their notices file
  // must still be beside the output (D-C36).
  const auto link_demands_res =
      TryCollectProgramLinkDemands(program, cgus, &TryVendorRoot);
  if (!link_demands_res) {
    return fail("E9000", link_demands_res.error());
  }
  const auto& link_demands = *link_demands_res;
  const auto& vendor_needed = link_demands.vendor_needed;
  if (!link_demands.system_links.empty() &&
      !build_identity.link_identity.empty()) {
    build_identity.link_identity +=
        "\nsys-" + link_libraries_key(link_demands.system_links);
  }
  // 6c review: the vendored install files (DEPS / ARCHIVES / NOTICE.txt, every
  // linked archive) join the link identity, so a changed archive or notice with
  // unchanged Agni objects relinks and rewrites the notices instead of taking
  // the CGU-hit path. The output's own notices file is a product, not an input
  // (its absence relinks, D-C36).
  if (!vendor_needed.empty() && !build_identity.link_identity.empty()) {
    const auto vendor_dir_res = TryVendorRoot();
    if (!vendor_dir_res) {
      return fail("E9000", vendor_dir_res.error());
    }
    const auto& vendor_dir = *vendor_dir_res;
    const auto link = VendorLinkInputs(vendor_needed, vendor_dir);
    build_identity.link_identity += "\nvendor-inputs";
    const auto notices = ThirdPartyNoticesPath(file_request.output);
    const auto is_vendor_archive = [&](const fs::path& file) {
      return std::find(link.m_Archives.begin(), link.m_Archives.end(), file) !=
             link.m_Archives.end();
    };
    for (const auto& file :
         VendorNoopInputs(link, vendor_dir, file_request.output)) {
      if (file == notices) {
        continue;
      }
      const auto limit = is_vendor_archive(file)
                             ? k_ObjectSizeLimit
                             : static_cast<uint64_t>(SourceSizeLimit());
      const auto digest = cache_state.stat_index.ProductDigestOf(file, limit);
      build_identity.link_identity +=
          "\n" + file.string() + "=" +
          (digest ? std::to_string(digest->m_Size) + ":" + ToHex(digest->m_Digest)
                  : std::string("unreadable"));
      if (digest) {
        timings.counters.bytes_hashed += digest->m_Size;
      }
    }
  }
  UnitInputs unit_input(
      program, &timings.counters.bytes_hashed,
      !inputs.unit_inputs.empty() ? &inputs.unit_inputs : nullptr);
  const ArtifactValidation validation{
      file_request, file_plan, build_identity, program,   cgus,
      cache,        snapshots, cache_state,    artifacts, timings};
  auto validated =
      validation.Run(library_header, unit_input, !vendor_needed.empty(),
                     summaries ? &*summaries : nullptr, warm);
  if (!validated) {
    return std::unexpected(validated.error());
  }
  if (!source.m_Diagnostics.empty()) {
    return 1;
  }
  const bool hit = *validated;
  // The record of the executable this build linked (none on a hit).
  std::optional<Digest> linked;
  // P2 b1: the linked executable's file_product_digest, read with its record
  // from the staged file published unchanged (rename), so the input manifest
  // need not re-read it.
  std::optional<FileDigest> linked_product;
  if (file_request.verbose && !file_request.json) {
    const progress::Hold quiet;
    std::cerr << '[' << k_ToolName << "] target=" << file_request.target
              << " opt=" << file_request.opt_level
              << " debug=" << file_plan.debug_name << " lto="
              << (file_plan.lto_key.empty() ? "off" : file_plan.lto_key)
              << " cgus=" << artifacts.misses.size() << '/' << cgu_count
              << " rebuilt\n";
  }
  if (!hit) {
    active = "code_generation";
    const Lowering::ErrorTraceScope error_trace_scope(
        file_request.error_traces);
    // staged_ir: scratch for a rejected CGU's text (reject); the --emit-llvm
    // texts go to staging/ir/<i>.ll, the objects to staging/cgu-<i>.o.
    const auto staged_ir = staging.path / "module.ll",
               staged_irs = staging.path / "ir",
               staged_runtime = staging.path / "panic.o",
               staged_int128 = staging.path / "builtins.a";
    if (file_request.emit_llvm) {
      std::error_code ir_ec;
      fs::create_directories(staged_irs, ir_ec);
      if (ir_ec) {
        return fail("E9000", "cannot create staged IR directory " +
                                 staged_irs.string() + ": " + ir_ec.message());
      }
    }
    // Linked beside the output so the final rename stays on one volume, at a
    // fixed name (reproducible debug PDB + exe, D507) unless a foreign entry
    // holds it.
    const auto staged_link = StageLinkOutput(file_request.output);
    const RemoveOnExit staged_output(staged_link.executable);
    // H1.2a: a Windows debug link writes its PDB beside the staged executable
    // and both are published together, so a failed link leaves no partial PDB
    // and the published executable never names a stale one.
    const RemoveOnExit staged_pdb(staged_link.pdb);
    // RF2.a1: a Windows DLL's import library, published with it.
    auto implib_name = staged_link.pdb;
    implib_name.replace_extension(".implib.lib");
    const RemoveOnExit staged_implib(implib_name);
    std::optional<progress::Scope> codegen_stage;
    const EmissionBatch emission{
        file_plan,  fault_plan,   program,   cgus,       library_header,
        cache,      staging.path, staged_ir, staged_irs, cache_state.secret,
        unit_input, artifacts};
    if (const auto emitted = emission.Run(*this, codegen_stage); !emitted) {
      return std::unexpected(emitted.error());
    }
    if (!source.m_Diagnostics.empty()) {
      return 1;
    }
    PublishBuiltObjects(program, cgus, snapshots, cache_state, artifacts,
                        file_request.jobs);
    timings.counters.cgus_reused += cgu_count - artifacts.misses.size();
    checks[active] = "passed";
    active = "link";
    const bool use_persistent_link_cache =
        cache_state.use_store && !file_request.no_incremental;
    const bool windows_os =
        std::string_view(file_plan.selected->os) == "windows";
    const bool coff_indexed_bundle = windows_os;
    const LinkRuntime runtime(file_request, file_plan, build_identity,
                              cache_state, link_demands, source, staged_runtime,
                              staged_int128, use_persistent_link_cache);
    if (!runtime.ok) {
      return 1;
    }
    const size_t link_threads = DefaultCodegenWorkers(
        SIZE_MAX, file_request.opt_level, file_request.jobs);
    const SharedDependencyPlan shared_plan{
        file_request, file_plan, build_identity, program,
        cgus,         artifacts, runtime,        staging,
        cache_state,  timings,   link_threads};
    const auto shared =
        shared_plan.Prepare(windows_os, use_persistent_link_cache);
    const auto link_inputs = OrderLinkInputs(
        shared_plan, shared, coff_indexed_bundle, use_persistent_link_cache);
    const bool is_reloadable = file_request.library_kind == "reloadable";
    const std::string reload_nonce =
        is_reloadable ? UniqueStagingSuffix() : std::string();
    const NativeCommandPlan command{
        file_request, file_plan,     program,       library_header, runtime,
        staging,      staged_output, staged_implib, staged_pdb,     cache,
        reload_nonce, windows_os,    is_reloadable};
    auto invocation =
        command.Prepare(source, shared, link_inputs, link_threads);
    if (!invocation) {
      if (!source.m_Diagnostics.empty()) {
        return 1;
      }
      return fail("E9000", invocation.error());
    }
    ++timings.counters.processes_spawned;
    const progress::Scope link_stage(progress::Stage::link, 1);
    if (!invocation->Execute(source, timings)) {
      return 1;
    }
    const LinkPublication publication{
        file_request,  file_plan,    build_identity, runtime,
        artifacts,     cache_state,  staging,        staged_output,
        staged_implib, staged_pdb,   staged_runtime, staged_irs,
        cache,         reload_nonce, is_reloadable};
    auto published =
        publication.Publish(source, timings, shared, linked_product);
    if (!published) {
      return fail("E9000", published.error());
    }
    linked = *published;
  } else {
    timings.hit = true;
    timings.counters.cgus_reused += cgu_count;
    // A hit is never an --emit-llvm build (D59): IR an earlier one left
    // describes another build.
    std::error_code stale_ir;
    fs::remove_all(cache_state.ir_directory, stale_ir);
  }
  checks["code_generation"] = "passed";
  checks["link"] = "passed";
  active.clear();
  // metadata.json, the CGU manifest and the input manifest (stage `metadata`).
  StageScope records("metadata");
  const BuildMetadata metadata{file_request, program,   cgus,
                               cache_state,  artifacts, timings};
  auto source_fingerprints_res = metadata.Write(source, file_plan, warm, cache);
  if (!source_fingerprints_res) {
    return fail("E9000", source_fingerprints_res.error());
  }
  auto source_fingerprints = std::move(*source_fingerprints_res);
  if (linked && cache_state.use_store) {
    if (auto pub = PublishObjectManifest(cgus, cache_state, artifacts, *linked);
        !pub) {
      return fail("E9000", pub.error());
    }
  }
  // RF2.b1: the header after the library it describes (CGU-hit builds too);
  // unchanged bytes are left alone so a host build does not see a newer header.
  if (!file_request.header_path.empty()) {
    const auto current =
        ReadBounded(file_request.header_path, library_header.m_Text.size() + 1);
    if (current.m_Status != BoundedRead::Status::Ok ||
        current.m_Text != library_header.m_Text) {
      std::error_code hdr_ec;
      fs::create_directories(file_request.header_path.parent_path(), hdr_ec);
      if (hdr_ec) {
        return fail("E9000",
                    "cannot create header directory " +
                        file_request.header_path.parent_path().string() + ": " +
                        hdr_ec.message());
      }
      if (auto wr = TryReplaceFileContents(file_request.header_path,
                                           library_header.m_Text);
          !wr) {
        return fail("E9000", wr.error());
      }
    }
  }
  if (!warm.reused) {
    if (auto pub = summary_plan.Publish(
            file_request, snapshots, timings,
            {program, cgus, artifacts.callees, inputs.unit_inputs,
             inputs.summary_reach_file,
             inputs.summary_reach ? &*inputs.summary_reach : nullptr,
             inputs.std_reach ? &*inputs.std_reach : nullptr,
             cache_state.use_store});
        !pub) {
      return fail("E9000", pub.error());
    }
  }
  const InputPublication publication{file_request, build_identity, program,
                                     cache_state, timings};
  auto recorded_inputs =
      publication.Write(input_manifest_file, request_slot, slot, vendor_needed,
                        warm, linked_product, cgu_count);
  if (!recorded_inputs) {
    return fail("E9000", recorded_inputs.error());
  }
  auto [saved_source_digests, vendor_files] = std::move(*recorded_inputs);
  cache_state.stat_index.Save();
  records.stop();
  // Scratch space belongs to the lock holder: remove it before releasing the
  // lock.
  staging_scope.reset();
  output_lock.reset();
  if (!file_request.timings_path.empty()) {
    if (auto wr = TryWriteWholeFile(file_request.timings_path,
                                    timings.json(native_tools::IsLlvmMapped()));
        !wr) {
      return fail("E9000", wr.error());
    }
  }
  if (!file_request.emit_deps_path.empty()) {
    if (auto dep = WriteDepfile(
            file_request, file_request.output.string(),
            CollectDependencies(file_request, program, models != nullptr,
                                vendor_files,
                                cache_state.placed_dev_deps_runtime));
        !dep) {
      return fail("E9000", dep.error());
    }
  }
  progress::stop();
  source.Report(file_request.json, checks, "build", file_request.target,
                std::cout, std::cerr, false, file_request.version);
  if (file_request.command == "run") {
    const auto run_res = TryRunProcess({file_request.output.string()});
    if (!run_res) {
      return fail("E9000", run_res.error());
    }
    return *run_res;
  }
  if (!file_request.json) {
    std::cout << "Built " << file_request.output.string()
              << (hit ? " (cache hit)" : "") << '\n';
  }
  WarmBuildData warm_data{
      cache_state.secret,   inputs.unit_inputs,
      source_fingerprints,  saved_source_digests,
      inputs.summary_reach, summaries ? &*summaries : nullptr};
  StoreWarmProgram(warm, source, program, &warm_data);
  // In daemon mode, NEVER call std::_Exit(0): return cleanly to the server
  // loop!
  if (daemon_is_server_process()) {
    return 0;
  }
  // Everything is on disk and the lock is released: end the process without
  // destroying the program, token and module tables (about 50 ms on a 100k-line
  // build, P1c 13 G9). Not in sanitized builds: _Exit skips the sanitizer
  // finalizers (TSan's exit 66 on a report, ASan/LSan's leak check), which
  // would blind G10 and the asan suite on exactly the path where the CGU pool
  // runs. A normal return keeps them.
#if CRUX_NO_FAST_EXIT
  return 0;
#else
  std::cout.flush();
  std::fflush(nullptr);
  std::_Exit(0);
#endif
}
}  // namespace Agni
