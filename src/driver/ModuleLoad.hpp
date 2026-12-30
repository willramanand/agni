#pragma once
#include <cstddef>

namespace Agni
{
struct BodySummaries;
struct FilePlan;
struct FileSession;
struct Module;
struct Program;
struct SnapshotPlan;
struct WarmRecheck;

void AppendTestImports(const FilePlan& filePlan, Module& module);

// The caller owns program storage. Snapshot hydration and the clean replay
// both bind summaries to that same stable program address.
struct ModuleLoad
{
    void Load(FileSession& session, const FilePlan& filePlan, Module& module, WarmRecheck& warm,
              SnapshotPlan& snapshots, BodySummaries* summaries, Program& program, bool syntaxFailed);
    void ReloadFromSource(FileSession& session, const FilePlan& filePlan, SnapshotPlan& snapshots,
                          BodySummaries* summaries, Program& program);

    std::size_t m_StdHydratedUnits = 0;
    std::size_t m_PkgHydratedUnits = 0;
    bool m_DeclOnlyStd = false;
};
} // namespace Agni
