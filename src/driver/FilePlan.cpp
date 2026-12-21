#include "driver/FilePlan.hpp"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

#include "backend/llvm/Targets.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FileRequest.hpp"
#include "lowering/api/Options.hpp"
#include "modules/SourcePlan.hpp"
#include "noop.hpp"
#include "platform/Files.hpp"
#include "platform/InputLimits.hpp"
#include "runtime_embed.hpp"
#include "source/SourceFile.hpp"
#include "support/Fingerprint.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;

void FilePlan::ResolveNativeCpu() {
  if (build.cpu != "native") return;
  ReadLlvmHostCpu(build.resolved_cpu, build.resolved_features);
  if (build.resolved_cpu.empty()) {
    build.resolved_cpu = default_target_cpu(*selected);
  }
}

FilePlan::FilePlan(FileRequest& request, Source& source)
    : library(!request.library_kind.empty()),
      selected(find_target(request.target)),
      build(ConfigureTarget(request, source)) {
  if (!ok) {
    return;
  }
  if (!CheckSanitizers(request, source) ||
      !ResolveObjectKeys(request, source) || !SelectRuntime(request, source)) {
    ok = false;
    return;
  }
  triple = selected->llvm_triple;
  if (!ReadSourcePlan(request, source)) {
    ok = false;
    return;
  }
  option = opt_option(request.opt_level);
  debug_name = request.debug_level == LoweringOptions::Debug::Full    ? "full"
               : request.debug_level == LoweringOptions::Debug::Lines ? "lines"
                                                                      : "none";
  backend_key = resolve_backend_key(
      request.backend, option, debug_name, !request.sanitize.empty(),
      request.library_kind, *selected, request.emit_llvm);

  for (const auto& [from, to] : request.remap) {
    remap_text += from;
    remap_text += '=';
    remap_text += to;
    remap_text += '\n';
  }
}

BuildConfig FilePlan::ConfigureTarget(FileRequest& request, Source& source) {
  const auto fail = [&](std::string code, std::string message) -> BuildConfig {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    ok = false;
    return {};
  };
  if (!selected) {
    return fail("E0901", "unknown target profile '" + request.target + "'");
  }
  if (request.profile == "release") {
    request.release = true;
  }
  if (request.opt_level < 0) {
    request.opt_level = request.release ? 2 : 0;
  }
  // P2 a6: every code-generation choice (CGU strategy + copies, runtime
  // variant, keys, recipe) follows the level, not the profile.
  optimize = request.opt_level > 0;
  if (request.lto == "thin" && !request.json) {
    std::cerr
        << "warning: --lto=thin runs full LTO (alias for --lto=full until true "
           "ThinLTO ships)\n";
  }
  thin_lto = (request.lto == "full" || request.lto == "thin") && optimize;
  lto_key = thin_lto ? std::string("full") : std::string();
  dev_shared_deps_active = resolve_dev_shared_deps(
      request.dev_shared_deps_flag, request.opt_level, request.library_kind,
      request.sanitize, request.no_incremental, false, *selected);
  if (const auto error = target_config_error(*selected, request.cpu,
                                             request.target_feature_changes);
      !error.empty()) {
    return fail("E0005", "--cpu / --target-feature: " + error);
  }
  // H5.3a slice 2: a project plan carries the profile chain and every package's
  // features (schema 2); the single-file flags would contradict it.
  if (!request.source_plan_path.empty() &&
      (!request.profile.empty() || !request.features.empty() ||
       !request.declared_features.empty())) {
    return fail(
        "E0005",
        "--profile / --feature / --declare-feature are single-file options; a "
        "source plan carries the profile and package features");
  }
  BuildConfig config = build_config(
      *selected, request.profile, request.release, request.features,
      request.declared_features, !request.source_plan_path.empty(), request.cpu,
      request.target_feature_changes);
  config.test_build = request.test_build;

  return config;
}

bool FilePlan::CheckSanitizers(const FileRequest& request, Source& source) {
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return false;
  };
  // H7.0b: every profile has a code generator (`codegen_only`); only the host
  // links.
  if (request.command != "check" && !request.emit_obj &&
      !native_target_available(*selected)) {
    return fail(
        "E0901",
        "native build backend for target '" + request.target +
            "' is unavailable; use check for cross-target analysis or build "
            "--emit-obj for its objects");
  }
  // H1.5 slice 5d (D516): a fuzzer build needs its target; only a fuzzer build
  // takes one.
  fuzzer = request.sanitize.find("fuzzer") != std::string::npos;
  if (fuzzer != !request.fuzz_target.empty()) {
    return fail(
        "E0005",
        fuzzer ? "--sanitize=" + request.sanitize + " needs --fuzz-target=FN"
               : std::string("--fuzz-target needs --sanitize=fuzzer or "
                             "--sanitize=address,fuzzer"));
  }
  address_sanitizer = request.sanitize.find("address") != std::string::npos;
  // R8.2 (D-R8.11): `thread` builds only where buildable_sanitizers lists it
  // (Linux).
  thread_sanitizer = request.sanitize == "thread";
  // Windows links the ASan DLL (D510); Linux links the static runtime (slice
  // 5b, D512).
  if (!request.sanitize.empty()) {
    const auto buildable = buildable_sanitizers(*selected);
    if (std::find(buildable.begin(), buildable.end(), request.sanitize) ==
        buildable.end()) {
      return fail("E0816",
                  "--sanitize=" + request.sanitize +
                      " is not available for target '" + request.target +
                      "' on this compiler");
    }
  }
  return true;
}

bool FilePlan::ResolveObjectKeys(const FileRequest& request, Source& source) {
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return false;
  };
  // The set as it enters keys, slot, link identity and the no-op context
  // (D509): a fuzzer build's shim calls its target, so the target is part of it
  // (D516).
  sanitize_key = request.fuzz_target.empty()
                     ? request.sanitize
                     : request.sanitize + " target=" + request.fuzz_target;
  // L3 (D639): a test build lowers the tests and its own entry: keyed apart.
  if (!request.test_modules_path.empty()) {
    if (!request.test_build && !request.bench_build) {
      return fail("E0005", "--test-modules needs --test or --bench");
    }
    auto listed = ReadBounded(request.test_modules_path, MetadataSizeLimit());
    if (listed.m_Status != BoundedRead::Status::Ok ||
        listed.m_Text.size() > MetadataSizeLimit()) {
      return fail("E0005", "cannot read the --test-modules list");
    }
    std::istringstream lines(listed.m_Text);
    for (std::string line; std::getline(lines, line);) {
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      if (!line.empty()) {
        test_modules.push_back(line);
      }
    }
  }
  if (request.test_build || request.bench_build) {
    const std::string tag = request.bench_build ? "bench" : "test";
    sanitize_key += sanitize_key.empty() ? tag : " " + tag;
    if (!test_modules.empty()) {
      // The extra modules change what is built, and a new file is no logged
      // input.
      std::string joined;
      for (const auto& name : test_modules) {
        joined += name + '\n';
      }
      sanitize_key += ":" + Fingerprint(joined).substr(0, 16);
    }
  }
  // R6a.8 (D988): the libraries shape the link; keyed like the driver
  // (project_main) keys them for its in-process no-op check. None -> keys
  // unchanged.
  if (const auto key = link_libraries_key(request.link_libraries);
      !key.empty()) {
    sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
  }
  // H5.2: a CPU / feature change shapes every object (CGU keys, slot, no-op).
  // H5.3a slice 2: profiles + package features are not keyed here: each unit's
  // CGU key hashes the evaluations its selection read (condition_inputs), the
  // no-op record the plan / the single-file flags (request.conditions).
  if (const auto key = target_config_key(build); !key.empty()) {
    sanitize_key += (sanitize_key.empty() ? "" : " ") + key;
  }
  // RF2.a2: the library kind shapes objects (dllexport) and the link (slot,
  // no-op record, as the driver keys it for its in-process check). Executables
  // keep their keys.
  if (library) {
    sanitize_key +=
        (sanitize_key.empty() ? "" : " ") +
        library_key(request.library_kind, request.header_path.string());
  }
  if (request.error_traces) {
    sanitize_key +=
        (sanitize_key.empty() ? "" : " ") + std::string("error-traces");
  }
  // H2.4a (D581): the checks shape every CGU's object, so a setting other than
  // the optimization level's default is keyed (CGU keys + no-op manifest); the
  // default keeps the keys it always had.
  unsafe_checks = request.unsafe_checks_flag.value_or(!request.release);
  unsafe_checks_key = unsafe_checks == !request.release
                          ? std::string()
                          : (unsafe_checks ? "on" : "off");
  return true;
}

bool FilePlan::SelectRuntime(const FileRequest& request, Source& source) {
  // --emit-obj links nothing, so it needs no embedded runtime (any profile,
  // D919).
  if (request.command != "check" && !request.emit_obj) {
    runtime_bytes = embedded_runtime(selected->llvm_triple, optimize,
                                     request.trace_resources, address_sanitizer,
                                     thread_sanitizer);
    int128_bytes = embedded_int128(selected->llvm_triple);
    if (runtime_bytes.empty() || int128_bytes.empty()) {
      const std::string missing = runtime_bytes.empty() && int128_bytes.empty()
                                      ? "panic runtime or int128 helpers"
                                  : runtime_bytes.empty() ? "panic runtime"
                                                          : "int128 helpers";
      RecordFailure(source,
                    Diagnostic{"E9000",
                               "this compiler embeds no " + missing +
                                   " for target '" + request.target +
                                   "'; rebuild the compiler on that host",
                               {0, 0}, source.Locate({0, 0})});
      return false;
    }
  }
  return true;
}

bool FilePlan::ReadSourcePlan(FileRequest& request, Source& source) {
  const auto fail = [&](std::string code, std::string message) -> bool {
    RecordFailure(source, Diagnostic{std::move(code), std::move(message),
                                     {0, 0}, source.Locate({0, 0})});
    return false;
  };
  // P1c 15: the source plan, the toolchain identity and the cache layout are
  // settled before the frontend: the no-op fast path (D42) needs them, and a
  // hit skips the frontend entirely. Failures that used to be reported after
  // the frontend still are.

  if (!request.source_plan_path.empty()) {
    if (!request.module_root.empty()) {
      return fail("E0005",
                  "--source-plan and --module-root cannot be combined");
    }
    source_plan = ::Agni::ReadSourcePlan(source, request.source_plan_path);
    if (!source_plan || !source.m_Diagnostics.empty()) {
      return false;
    }
    if (!source_plan->m_Profiles.empty()) {
      // The chain base picks the optimization level the driver passes as
      // --release; a plan whose base disagrees with the flag would key and
      // build the wrong mode.
      if ((source_plan->m_Profiles.back() == "release") != request.release) {
        return fail(
            "E0005",
            request.release
                ? "--release contradicts the source plan's dev profile chain"
                : "the source plan's release profile chain needs --release");
      }
      build.profiles = source_plan->m_Profiles;
    }
    for (const auto& [id, package] : source_plan->m_Packages) {
      build.packages.push_back(
          {id, package.m_Features, package.m_DeclaredFeatures});
    }
    std::sort(build.packages.begin(), build.packages.end(),
              [](const BuildConfig::PackageFeatures& left,
                 const BuildConfig::PackageFeatures& right) {
                return left.id < right.id;
              });
  }
  if (request.module_root.empty()) {
    request.module_root = fs::path(source.m_Path).parent_path();
  }
  return true;
}
}  // namespace Agni
