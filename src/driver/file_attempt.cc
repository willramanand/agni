#include "driver/file_attempt.h"

#if defined(__cpp_exceptions)
#include <exception>
#endif
#include <filesystem>
#include <iostream>
#include <optional>
#include <system_error>

#include "diagnostic_render.hpp"
#include "diagnostics/recovery.h"
#if defined(__cpp_exceptions)
#include "diagnostics/stop.h"
#endif
#include "driver/file_export.h"
#include "driver/file_request.h"
#include "driver/file_session.h"
#include "driver/information.h"
#include "platform/environment.h"
#include "platform/process_tuning.h"
#include "progress.hpp"
#include "source/source_file.h"
#include "stage_timer.hpp"
#include "support/stage_timer.h"

namespace crux {
namespace fs = std::filesystem;
namespace {
// Only the current attempt contributes to its stage map, including any
// nested loader/checker scopes. Restore the previous binding on every exit.
class ActiveStages {
 public:
  explicit ActiveStages(StageMap& stages) : previous_(active_stages) {
    active_stages = &stages;
  }
  ActiveStages(const ActiveStages&) = delete;
  ActiveStages& operator=(const ActiveStages&) = delete;
  ~ActiveStages() { active_stages = previous_; }

 private:
  StageMap* const previous_;
};
}  // namespace

FileSession::FileSession(int argc, char** argv, const FileExporter& exporter)
    : file_request(argc, argv, exporter) {
  timings.adopt_driver_origin();
}

bool FileSession::Prepare(int argc, char** argv) {
  if (!file_request.ParseOptions(argc, argv, source)) {
    return false;
  }
  if (HandleInformationRequest(file_request, source)) {
    return false;
  }
  SetProcessPriority(ResolveProcessPriority(file_request.priority_flag));
  if (!file_request.ValidateCompilation(source)) {
    return false;
  }
  // Under the project driver (stderr captured) the driver decides:
  // AGNI_PROGRESS=always plus AGNI_INTERNAL_PROGRESS_CONSOLE=1 = draw on the
  // terminal itself. Test-only: =stderr = draw the terminal line on stderr
  // anyway, at every stage start.
  if (const auto mode =
          progress::resolve(file_request.progress_flag, file_request.json)) {
    const auto console_env =
        TryEnvironmentValue("AGNI_INTERNAL_PROGRESS_CONSOLE");
    const auto console_value =
        console_env ? *console_env : std::optional<std::string>{};
    const bool plain = *mode == progress::Mode::plain;
    const bool console = plain && console_value.value_or("") == "1";
    const bool on_stderr = plain && console_value.value_or("") == "stderr";
    progress::draw_at_begin(on_stderr);
    progress::start(console || on_stderr ? progress::Mode::tty : *mode,
                    console);
  }
  set_diagnostic_color(
      resolve_color(file_request.color_flag, file_request.json));
  set_diagnostic_style(
      resolve_diagnostic_style(file_request.diagnostic_style_flag,
                               file_request.color_flag, file_request.json));
  std::error_code input_ec;
  const auto abs_input = fs::absolute(file_request.input, input_ec);
  source.path =
      (input_ec ? file_request.input : abs_input).lexically_normal().string();

  return true;
}

void FileSession::RecordFailure() {
  if (!active.empty()) {
    checks[active] = !source.diagnostics.empty() &&
                             (source.diagnostics.back().code == "E0901" ||
                              source.diagnostics.back().code == "E0902")
                         ? "unsupported"
                         : "failed";
  }
}
int FileSession::ReportFailure() const {
  progress::stop();
  source.report(
      file_request.json, checks,
      file_request.command == "check" || file_request.command == "capabilities"
          ? file_request.command
          : "build",
      file_request.target, std::cout, std::cerr, false, file_request.version);
  return 1;
}

int RunFileAttempt(int argc, char** argv, const FileExporter& exporter,
                   FileAttempt attempt, bool* summary_stale) {
  if (summary_stale) {
    *summary_stale = false;
  }
  FileSession session(argc, argv, exporter);
  const ActiveStages stages(session.timings.stages);
  const progress::Session progress_session;
  ClearThreadBail();
#if defined(__cpp_exceptions)
  // Wave R6g-final: auto-eliminated under -fno-exceptions.
  try {
#endif
    if (!session.Prepare(argc, argv)) {
      if (HasThreadBail() || !session.source.diagnostics.empty()) {
        ClearThreadBail();
        session.RecordFailure();
        return session.ReportFailure();
      }
      return 0;
    }
    auto result = session.Execute(attempt);
    if (!result) {
      ClearThreadBail();
      if (summary_stale) {
        *summary_stale = true;
        return 0;
      }
      session.source.diagnostics.push_back(
          {"E9000", "stale module summary", {0, 0}, std::nullopt});
      if (!session.active.empty()) {
        session.checks[session.active] = "failed";
      }
      return session.ReportFailure();
    }
    if (HasThreadBail() || !session.source.diagnostics.empty()) {
      ClearThreadBail();
      session.RecordFailure();
      return session.ReportFailure();
    }
    return *result;
#if defined(__cpp_exceptions)
  } catch (const Stop&) {
    ClearThreadBail();
    session.RecordFailure();
  } catch (const std::exception& error) {
    ClearThreadBail();
    session.source.diagnostics.push_back(
        {"E9000", error.what(), {0, 0}, std::nullopt});
    if (!session.active.empty()) {
      session.checks[session.active] = "failed";
    }
  }
  return session.ReportFailure();
#endif
}
}  // namespace crux
