#ifndef AGNI_SRC_DRIVER_FILE_CHECK_H_
#define AGNI_SRC_DRIVER_FILE_CHECK_H_
#include <expected>

#include "ffi/CHeader.hpp"
#include "model/SummaryStale.hpp"
namespace Agni {
struct FileSession;
struct FilePlan;
struct ModuleLoad;
struct SnapshotPlan;
struct Program;
struct BodySummaries;

struct FileCheckOptions {
  bool executable;
  bool syntax_failed;
};

// On a recovered parse, check the available declarations and report partial
// progress without borrowing or lowering. On success the returned ABI symbol
// and header bytes describe the same checked program.
[[nodiscard]] std::expected<CHeader, SummaryStale> CheckFileProgram(
    FileSession& session, const FilePlan& file_plan, ModuleLoad& modules,
    SnapshotPlan& snapshots, Program& program, BodySummaries* summaries,
    FileCheckOptions options);
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_FILE_CHECK_H_
