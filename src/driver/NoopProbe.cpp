#include "driver/NoopProbe.hpp"

#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "backend/IrFailure.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/Dependencies.hpp"
#include "driver/FileRequest.hpp"
#include "driver/FileSession.hpp"
#include "native_tools.hpp"
#include "noop.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "progress.hpp"
#include "source/SourceFile.hpp"
#include "verify_incremental.hpp"

namespace Agni {
namespace fs = std::filesystem;

NoopProbe::NoopProbe(const FileRequest& file_request,
                     const NoopRequest& request, Timings& timings,
                     IrFault fault) {
  // P2 b1: `agni build` ran this same check in its own process to a miss just
  // before starting the compiler. Clear the flag so children do not inherit it.
  const auto noop_checked_env =
      TryEnvironmentValue("AGNI_INTERNAL_NOOP_CHECKED");
  const bool noop_checked =
      noop_checked_env && *noop_checked_env == std::optional<std::string>("miss");
  if (noop_checked) {
    (void)ProcessVariable("AGNI_INTERNAL_NOOP_CHECKED").Apply();
  }
  const bool input_fast_path =
      !noop_checked && !file_request.no_incremental &&
      file_request.command != "check" && !file_request.emit_llvm &&
      !file_request.emit_obj && file_request.layout_path.empty() &&
      file_request.panic_gate.entries.empty() &&
      file_request.panic_gate.allowlist_path.empty() &&
      fault == IrFault::None && noop_allowed(request);
  std::string noop_explain;
  hit = input_fast_path
            ? check_noop(request, timings, secret_value, entry_read,
                         file_request.explain_cache ? &noop_explain : nullptr)
            : std::nullopt;
  if (file_request.explain_cache && !noop_explain.empty()) {
    const progress::Hold quiet;
    std::cerr << noop_explain;
  } else if (file_request.explain_cache && !input_fast_path && !noop_checked &&
             (file_request.command == "build" ||
              file_request.command == "run")) {
    const progress::Hold quiet;
    std::cerr << (file_request.no_incremental
                      ? "[cache] noop skipped: --no-incremental\n"
                      : "[cache] noop skipped: fast path disabled by build "
                        "options or "
                        "environment\n");
  }
}

int ReuseOutput(FileSession& session, const NoopRequest& request,
                const NoopHit& hit) {
  const auto& file_request = session.file_request;
  // D42: nothing ran, nothing is rewritten (metadata.json untouched, LLVM never
  // loaded); every check passed when the manifest was written and its inputs
  // are equal.
  if (!file_request.timings_path.empty()) {
    if (auto wr = TryWriteWholeFile(
            file_request.timings_path,
            session.timings.json(native_tools::IsLlvmMapped()));
        !wr) {
      RecordFailure(session.source,
                    Diagnostic{"E9000", wr.error(), {0, 0},
                               session.source.Locate({0, 0})});
      return 1;
    }
  }
  if (auto dep = WriteDepfile(file_request, hit.output.string(),
                              hit.dep_inputs);
      !dep) {
    RecordFailure(session.source,
                  Diagnostic{"E9000", dep.error(), {0, 0},
                             session.source.Locate({0, 0})});
    return 1;
  }
  if (const auto record_env = TryEnvironmentValue("AGNI_INTERNAL_BUILD_RECORD");
      record_env && *record_env && !(*record_env)->empty()) {
    const auto& record = *record_env;
    std::error_code ec;
    const auto abs = fs::absolute(hit.output, ec);
    if (auto wr = TryWriteWholeFile(
            *record, build_record_header(ec ? hit.output : abs, true));
        !wr) {
      RecordFailure(session.source,
                    Diagnostic{"E9000", wr.error(), {0, 0},
                               session.source.Locate({0, 0})});
      return 1;
    }
  }
  if (file_request.strict_build) {
    progress::stop();
    session.source.Report(file_request.json, session.checks, "build",
                          file_request.target, std::cout, std::cerr, false,
                          file_request.version);
    return 0;
  }
  const auto [out, err] =
      noop_hit_report(request, file_request.json, file_request.target,
                      hit.output, file_request.version);
  std::cout << out;
  std::cerr << err;
  if (file_request.command == "run") {
    const auto run_res = TryRunProcess({hit.output.string()});
    if (!run_res) {
      RecordFailure(session.source,
                    Diagnostic{"E9000", run_res.error(), {0, 0},
                               session.source.Locate({0, 0})});
      return 1;
    }
    return *run_res;
  }
  return 0;
}
}  // namespace Agni
