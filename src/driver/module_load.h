#ifndef AGNI_SRC_DRIVER_MODULE_LOAD_H_
#define AGNI_SRC_DRIVER_MODULE_LOAD_H_
#include <cstddef>

namespace Agni {
struct BodySummaries;
struct FilePlan;
struct FileSession;
struct Module;
struct Program;
struct SnapshotPlan;
struct WarmRecheck;

void AppendTestImports(const FilePlan& file_plan, Module& module);

// The caller owns program storage. Snapshot hydration and the clean replay
// both bind summaries to that same stable program address.
struct ModuleLoad {
  void Load(FileSession& session, const FilePlan& file_plan, Module& module,
            WarmRecheck& warm, SnapshotPlan& snapshots,
            BodySummaries* summaries, Program& program, bool syntax_failed);
  void ReloadFromSource(FileSession& session, const FilePlan& file_plan,
                        SnapshotPlan& snapshots, BodySummaries* summaries,
                        Program& program);

  std::size_t std_hydrated_units = 0;
  std::size_t pkg_hydrated_units = 0;
  bool decl_only_std = false;
};
}  // namespace Agni
#endif  // AGNI_SRC_DRIVER_MODULE_LOAD_H_
