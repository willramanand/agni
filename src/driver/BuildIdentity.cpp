#include "driver/BuildIdentity.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <system_error>
#include <utility>

#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "link/LinkOptions.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "support/Fingerprint.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;

BuildIdentity::BuildIdentity(const FileRequest& file_request,
                             const FilePlan& file_plan, Source& source,
                             std::string build_id)
    : compiler_identity(std::move(build_id)) {
  // Use the same toolchain environment as the project driver (D70 / D71).
  const auto exe = TryExecutablePath();
  if (!exe) {
    RecordFailure(source,
                  Diagnostic{"E9000", exe.error(), {0, 0},
                             source.Locate({0, 0})});
    ok = false;
    return;
  }
  request.toolchain = noop_toolchain(*exe, compiler_identity);
  llvm_missing =
      file_request.command != "check" && request.toolchain.llvm_missing;
  linker_missing =
      file_request.command != "check" && request.toolchain.linker_missing;
  if (file_request.command != "check") {
    if (!ResolveLinkInputs(file_request, file_plan, source)) {
      ok = false;
      return;
    }
  }
  // D42 / D64: the request's input manifest: per source, explicit output (none
  // = the default output, recorded in the manifest), options. With -o it shares
  // the CGU slot.
  request.source_path = source.m_Path;
  request.module_root = file_request.module_root;
  std::error_code out_ec;
  request.requested_output =
      file_request.output.empty()
          ? fs::path{}
          : [&] {
              const auto abs = fs::absolute(file_request.output, out_ec);
              return (out_ec ? file_request.output : abs).lexically_normal();
            }();
  request.cache_root = file_request.cache_root;
  request.timings_path = file_request.timings_path;
  request.emit_deps_path = file_request.emit_deps_path;
  request.source_plan_path = file_request.source_plan_path;
  request.source_plan = file_plan.source_plan.get();
  request.target = file_plan.selected;
  request.option = file_plan.option;
  request.trace = file_request.trace_resources;
  request.debug = file_plan.debug_name;
  request.remap = file_plan.remap_text;
  request.sanitize = file_plan.sanitize_key;
  request.unsafe_checks = file_plan.unsafe_checks_key;
  if (!file_plan.source_plan) {
    request.conditions =
        build_conditions_key(file_plan.build);  // with a plan: in its identity
  }
  request.jobs = file_request.jobs;
  request.borrow_work_scale = BorrowWorkScale();
  // H1.3a: debug level + remap are input-manifest context fields
  // (crux-input-3), so debug builds take the no-op too and a level change is a
  // miss.
  // --emit-llvm builds never use the store (D59), nor this; the rest is
  // noop_allowed. R6a-5: the panic gate is no part of the request identity, so
  // a gated build never takes the fast path (a hit would skip the gate the
  // previous, ungated build never ran). RF2.a2: a library build keys its kind
  // (sanitize_key); its side products are checked by kind
  // (library_products_missing).
  request.library = file_request.library_kind;
  request.header = file_request.header_path.string();
  request.link_archives = file_request.link_archives;
  request.link_cpp = file_request.link_cpp;
  request.lto = file_plan.lto_key;
  request.backend = file_plan.backend_key;
  request.dev_shared_deps = file_plan.dev_shared_deps_active;
}

bool BuildIdentity::ResolveLinkInputs(const FileRequest& file_request,
                                      const FilePlan& file_plan,
                                      Source& source) {
  // D41: the code generator's identity keys every CGU object; the link-side
  // toolchain below (environment, linker, runtime) only the executable record.
  llvm_identity = request.toolchain.llvm;
  std::string toolchain = llvm_identity + "\n" + compiler_identity;
  toolchain += "\nenvironment=" + request.toolchain.environment;
  if (!linker_missing) {
    toolchain += "\nlinker=" + request.toolchain.linker;
  }
  // The panic runtime is precompiled into this compiler (runtime_embed.hpp);
  // its bytes are keyed by content, so no runtime cache slot exists
  // (crux-runtime-3 slots are ignored). crux-runtime-5 (H1.7): the H1.5 variant
  // set (ASan runtimes) + the H1.6 trace printer. crux-runtime-6 (R1d step 2,
  // D531): + the int128 helper archive. crux-runtime-7 (H7.2): that archive
  // (builtins.a) gains the f16 / bf16 helpers. crux-runtime-8 (H7.7, D920): +
  // the crux_math_* functions (vendored LLVM libc).
  runtime_fp = Fingerprint(file_plan.runtime_bytes);
  int128_fp = Fingerprint(file_plan.int128_bytes);
  const std::string runtime_context =
      "crux-runtime-8\n" + runtime_fp + "\n" + int128_fp;
  // What the executable is linked with besides the CGU objects (D40 executable
  // record). H1.1 (D76): the debug level shapes the link (Windows /DEBUG +
  // PDB). crux-link-3: H1.6b /PDBSOURCEPATH (D523) changes the PDB. crux-link-4
  // (VG G3a/G3b): + [c-source] archives and C++ runtime flag. crux-link-6
  // (Phase 4B): fast dev link tuning (O0 NOICF, Windows lldignoreenv +
  // winsysroot, and pre-archived stdlib bundles).
  // crux-link-7 (Phase 5A): fast_x64 vs LLVM backend isolation.
  link_identity = "crux-link-7\n" + toolchain + "\n" + file_plan.triple + "\n" +
                  file_plan.option + "\n" + runtime_context +
                  "\ndebug=" + file_plan.debug_name +
                  "\nbackend=" + file_plan.backend_key;
  if (const auto std_bundle = TryEnvironmentValue("AGNI_INTERNAL_STD_BUNDLE");
      std_bundle && *std_bundle == std::optional<std::string>("off")) {
    link_identity += "\nstd_bundle=off";
  }
  if (file_plan.library) {
    link_identity +=
        "\nlibrary=" + file_request.library_kind;  // RF2.a1: another link line
  }
  // D-C37: the test-only vendored metadata / root overrides change what is
  // linked.
  for (const char* name :
       {"AGNI_INTERNAL_VENDOR_LINKS", "AGNI_INTERNAL_VENDOR_ROOT"}) {
    if (const auto value_env = TryEnvironmentValue(name);
        value_env && *value_env && !(*value_env)->empty()) {
      link_identity += std::string("\n") + name + "=" + **value_env;
    }
  }
  if (!file_request.sanitize.empty()) {
    // H1.5 (D509): the ASan link arguments + runtime DLL shape the executable.
    link_identity += "\nsanitize=" + file_plan.sanitize_key + "\n" +
                     AsanRuntimeDll().string();
  }
  if (!file_request.link_libraries.empty()) {
    link_identity +=
        "\n" + link_libraries_key(file_request.link_libraries);  // R6a.8
  }
  for (const auto& archive : file_request.link_archives) {
    std::error_code ec;
    const auto abs = fs::weakly_canonical(fs::path(archive), ec);
    if (ec || !fs::is_regular_file(abs, ec)) {
      RecordFailure(source,
                    Diagnostic{"E9002", "missing --link-archive file: " + archive,
                               {0, 0}, source.Locate({0, 0})});
      return false;
    }
    const auto fp = TryFileFingerprint(abs);
    if (!fp) {
      RecordFailure(source,
                    Diagnostic{"E9002",
                               "cannot fingerprint --link-archive file: " +
                                   archive + ": " + fp.error(),
                               {0, 0}, source.Locate({0, 0})});
      return false;
    }
    link_identity += "\narchive=" + archive + ":" + *fp;
  }
  if (file_request.link_cpp) {
    link_identity += "\ncpp=1";
  }
  if (!file_plan.lto_key.empty()) {
    link_identity += "\nlto=" + file_plan.lto_key;
  }
  if (file_plan.dev_shared_deps_active) {
    link_identity += "\ndev_shared_deps=1";
  }
  return true;
}
}  // namespace Agni
