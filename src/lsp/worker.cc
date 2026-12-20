// The analysis worker thread (D212).
#include "lsp/worker.h"

#include <cstddef>
#include <cstdio>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <utility>

#include "base/cancellation.h"
#include "lsp/documents.h"
#include "lsp/transport.h"
#include "lsp/workspace.h"
#include "stack.hpp"
#include "support/tool_name.h"

namespace crux::lsp {
AnalysisWorker::AnalysisWorker(std::function<void()> done_hook)
    : finished_(std::move(done_hook)) {
  // The frontend recurses per nesting level, so analyses need the frontend
  // stack. When that thread cannot start, the loop runs on this plain thread
  // under its smaller budget (the depth guards shrink, as for
  // run_on_frontend_stack).
  thread_ = std::thread([this] {
    try {
      if (run_on_frontend_threads(1, [this](size_t) { Loop(); }) == 0) {
        Loop();
      }
    } catch (const std::exception& error) {
      const auto cli = tool_name;
      std::fprintf(stderr, "%.*s lsp: analysis worker stopped: %s\n",
                   static_cast<int>(cli.size()), cli.data(), error.what());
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
    try {
      const CancellationScope cancellation(job->cancel.get());
      if (job->workspace) {
        result.workspace = BuildWorkspace(*job->workspace);
      } else {
        result.analysis =
            Analyze(job->path, *job->text, job->version, *job->overlays,
                    *job->target, job->probing, job->base, job->focus,
                    job->trust_disk, job->test_build);
      }
    } catch (const AnalysisCancelled&) {
      result.cancelled = true;
    } catch (const std::exception& error) {
      result.error = error.what();
      if (transport_hooks.internal_error) {
        transport_hooks.internal_error(result.error);
      }
    } catch (...) {
      result.error = "unknown exception";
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
}  // namespace crux::lsp
