// The analysis worker thread (D212).
#include "lsp/Worker.hpp"

#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "base/Cancellation.hpp"
#include "diagnostics/Recovery.hpp"
#include "lsp/Documents.hpp"
#include "lsp/Workspace.hpp"
#include "lsp/WorkspaceCache.hpp"
#include "Stack.hpp"

namespace Agni::Lsp
{
AnalysisWorker::AnalysisWorker(std::function<void()> doneHook) : m_Finished(std::move(doneHook))
{
    // The frontend recurses per nesting level, so analyses need the frontend
    // stack. When that thread cannot start, the loop runs on this plain thread
    // under its smaller budget (the depth guards shrink, as for
    // run_on_frontend_stack).
    m_Thread = std::thread(
        [this]
        {
            if (RunOnFrontendThreads(1,
                                     [this](size_t)
                                     {
                                         Loop();
                                     }) == 0)
            {
                Loop();
            }
        });
}
AnalysisWorker::~AnalysisWorker()
{
    {
        const std::lock_guard k_Lock(m_Mutex);
        m_Stopping = true;
        if (m_Running)
        {
            m_Running->store(true);
        }
    }
    m_Wake.notify_all();
    m_Thread.join();
}
void AnalysisWorker::Submit(const AnalysisJob& job)
{
    {
        const std::lock_guard k_Lock(m_Mutex);
        m_Queued = job;
    }
    m_Wake.notify_all();
}
auto AnalysisWorker::Take() -> std::optional<AnalysisDone>
{
    const std::lock_guard k_Lock(m_Mutex);
    return std::exchange(m_Done, std::nullopt);
}
void AnalysisWorker::Loop()
{
    WorkspaceCache cache;
    for (;;)
    {
        std::optional<AnalysisJob> job;
        {
            std::unique_lock lock(m_Mutex);
            m_Wake.wait(lock,
                        [&]
                        {
                            return m_Stopping || m_Queued.has_value();
                        });
            if (m_Stopping)
            {
                return;
            }
            job = std::exchange(m_Queued, std::nullopt);
            if (!job)
            {
                continue;
            }
            m_Running = job->m_Cancel;
        }
        AnalysisDone result;
        result.m_Ticket = job->m_Ticket;
        ClearThreadBail();
        {
            const CancellationScope k_Cancellation(job->m_Cancel.get());
            if (job->m_Workspace)
            {
                result.m_Workspace = BuildWorkspace(*job->m_Workspace, cache);
            }
            else
            {
                result.m_Analysis =
                    Analyze(job->m_Path, *job->m_Text, job->m_Version, *job->m_Overlays, *job->m_Target, job->m_Probing,
                            job->m_Base, job->m_Focus, job->m_TrustDisk, job->m_TestBuild, job->m_LanguageModeOverride);
            }
            if (CurrentThreadBail() == ThreadBailKind::Cancelled)
            {
                result.m_Cancelled = true;
                result.m_Analysis.reset();
                result.m_Workspace.reset();
                ClearThreadBail();
            }
            else if (HasThreadBail())
            {
                ClearThreadBail();
            }
        }
        job.reset(); // the snapshots die here, not on the main thread's watch
        {
            const std::lock_guard k_Lock(m_Mutex);
            m_Running.reset();
            m_Done = std::move(result);
        }
        m_Finished();
    }
}
} // namespace Agni::Lsp
