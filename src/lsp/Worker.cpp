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
#include "stack.hpp"

namespace Agni::lsp {
AnalysisWorker::AnalysisWorker(std::function<void()> done_hook)
    : finished_(std::move(done_hook)) {
  // The frontend recurses per nesting level, so analyses need the frontend
  // stack. When that thread cannot start, the loop runs on this plain thread
  // under its smaller budget (the depth guards shrink, as for
  // run_on_frontend_stack).
  thread_ = std::thread([this] {
    if (run_on_frontend_threads(1, [this](size_t) { Loop(); }) == 0) {
      Loop();
    }
  });
}
AnalysisWorker::~AnalysisWorker() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
    if (running_) {
      running_->store(true);
    }
  }
  wake_.notify_all();
  thread_.join();
}
void AnalysisWorker::Submit(AnalysisJob job) {
  {
    std::lock_guard lock(mutex_);
    queued_ = std::move(job);
  }
  wake_.notify_all();
}
std::optional<AnalysisDone> AnalysisWorker::Take() {
  std::lock_guard lock(mutex_);
  return std::exchange(done_, std::nullopt);
}
void AnalysisWorker::Loop() {
  for (;;) {
    std::optional<AnalysisJob> job;
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [&] { return stopping_ || queued_.has_value(); });
      if (stopping_) {
        return;
      }
      job = std::exchange(queued_, std::nullopt);
      running_ = job->cancel;
    }
    AnalysisDone result;
    result.ticket = job->ticket;
    ClearThreadBail();
    {
      const CancellationScope cancellation(job->cancel.get());
        if (job->workspace) {
          result.workspace = BuildWorkspace(*job->workspace);
        } else {
          result.analysis =
              Analyze(job->path, *job->text, job->version, *job->overlays,
                      *job->target, job->probing, job->base, job->focus,
                      job->trust_disk, job->test_build);
        }
        if (CurrentThreadBail() == ThreadBailKind::Cancelled) {
          result.cancelled = true;
          result.analysis.reset();
          result.workspace.reset();
          ClearThreadBail();
        } else if (HasThreadBail()) {
          ClearThreadBail();
        }
    }
    job.reset();  // the snapshots die here, not on the main thread's watch
    {
      std::lock_guard lock(mutex_);
      running_.reset();
      done_ = std::move(result);
    }
    finished_();
  }
}
}  // namespace Agni::lsp
