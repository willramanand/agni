#pragma once

// The analysis worker (D212): one thread on the frontend stack runs every
// analysis. The main thread owns documents and output, hands the worker an
// immutable job and gets an immutable Analysis back; nothing else is shared
// between the two.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "lsp/Workspace.hpp"

namespace Agni::Lsp
{
// Everything one analysis reads, copied or shared immutably at submission.
struct AnalysisJob
{
    uint64_t m_Ticket = 0;
    Fs::path m_Path;
    std::shared_ptr<const std::string> m_Text;
    int64_t m_Version = 0;
    std::shared_ptr<Overlays> m_Overlays = std::make_shared<Overlays>(); // not copyable itself
    const TargetDescription* m_Target = nullptr;
    bool m_TestBuild = true;
    std::optional<LanguageMode> m_LanguageModeOverride;
    bool m_Probing = false;
    std::optional<size_t> m_Focus; // a probe's cursor byte offset (D270)
    bool m_TrustDisk = false;      // the base's disk view is current (D272)
    // The document's latest earlier analysis (an older version) for a root
    // recheck (D241): from submission on, only the worker touches its program.
    std::shared_ptr<Analysis> m_Base;
    // Set by the main thread to stop the job at its next declaration boundary.
    std::shared_ptr<std::atomic<bool>> m_Cancel = std::make_shared<std::atomic<bool>>(false);
    // Set: a workspace index build (R3c.3) instead of a document analysis; the
    // fields above but `ticket` and `cancel` are unused then.
    std::shared_ptr<const WorkspaceJob> m_Workspace;
};
struct AnalysisDone
{
    uint64_t m_Ticket = 0;
    std::shared_ptr<Analysis> m_Analysis;        // null when cancelled or failed
    std::shared_ptr<WorkspaceIndex> m_Workspace; // a finished workspace build
    bool m_Cancelled = false;
    std::string m_Error; // an exception escaped the analysis
};
class AnalysisWorker
{
public:
    // `finished` runs on the worker thread after each job's result is ready for
    // take().
    explicit AnalysisWorker(std::function<void()> doneHook);
    ~AnalysisWorker(); // cancels the running job and joins the thread
    AnalysisWorker(const AnalysisWorker&) = delete;
    auto operator=(const AnalysisWorker&) -> AnalysisWorker& = delete;
    // One job at a time: submit only after the previous job's result was taken.
    void Submit(const AnalysisJob& job);
    auto Take() -> std::optional<AnalysisDone>;

private:
    void Loop();
    std::function<void()> m_Finished;
    std::mutex m_Mutex;
    std::condition_variable m_Wake;
    std::optional<AnalysisJob> m_Queued;
    std::optional<AnalysisDone> m_Done;
    std::shared_ptr<std::atomic<bool>> m_Running; // cancel flag of the job in progress
    bool m_Stopping = false;
    std::thread m_Thread;
};
} // namespace Agni::Lsp
