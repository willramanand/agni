#pragma once
#include <expected>

#include "ffi/CHeader.hpp"
#include "model/SummaryStale.hpp"
namespace Agni
{
struct FileSession;
struct FilePlan;
struct ModuleLoad;
struct SnapshotPlan;
struct Program;
struct BodySummaries;

struct FileCheckOptions
{
    bool m_Executable;
    bool m_SyntaxFailed;
};

// On a recovered parse, check the available declarations and report partial
// progress without borrowing or lowering. On success the returned ABI symbol
// and header bytes describe the same checked program.
[[nodiscard]]
auto CheckFileProgram(FileSession& session, const FilePlan& filePlan, ModuleLoad& modules, SnapshotPlan& snapshots,
                      Program& program, BodySummaries* summaries, FileCheckOptions options)
    -> std::expected<CHeader, SummaryStale>;
} // namespace Agni
