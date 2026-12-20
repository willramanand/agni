#include "daemon/CompileWorker.hpp"

#include "daemon/Transport.hpp"
#include "support/tool_name.h"

#include <exception>
#include <string>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace crux::daemon_internal {

CompileWorker::CompileWorker(CompileWorkerContext ctx) : ctx_(std::move(ctx)) {}

CompileWorker::~CompileWorker() {
    try {
        stop_and_join();
    } catch (...) { // NOLINT(bugprone-empty-catch): destructor must not throw
    }
}

int64_t CompileWorker::elapsed_since_start_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - ctx_.started)
        .count();
}

void CompileWorker::close_pending_item(PendingCompile& item) {
#ifdef _WIN32
    if (item.pipe != INVALID_HANDLE_VALUE) {
        DisconnectNamedPipe(item.pipe);
        CloseHandle(item.pipe);
        item.pipe = INVALID_HANDLE_VALUE;
    }
#else
    if (item.client_fd >= 0) {
        ::close(item.client_fd);
        item.client_fd = -1;
    }
#endif
}

bool CompileWorker::can_enqueue() {
    const std::lock_guard<std::mutex> lock(queue_mu_);
    return compile_queue_.size() < daemon_max_queued_compiles;
}

bool CompileWorker::try_enqueue(PendingCompile item) {
    bool queued = false;
    {
        const std::lock_guard<std::mutex> lock(queue_mu_);
        if (compile_queue_.size() < daemon_max_queued_compiles) {
            compile_queue_.push_back(std::move(item));
            ctx_.last_activity_ms.store(elapsed_since_start_ms(), std::memory_order_release);
            ctx_.inflight_compiles.fetch_add(1, std::memory_order_acq_rel);
            queued = true;
        }
    }
    if (queued) {
        queue_cv_.notify_one();
    }
    return queued;
}

void CompileWorker::start() {
    worker_ = std::thread([this]() { run(); });
}

void CompileWorker::stop_and_join() {
    std::deque<PendingCompile> leftover;
    {
        const std::lock_guard<std::mutex> lock(queue_mu_);
        queue_shutdown_ = true;
        leftover.swap(compile_queue_);
    }
    queue_cv_.notify_all();
    for (auto& item : leftover) {
        close_pending_item(item);
        ctx_.inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void CompileWorker::run() {
    for (;;) {
        PendingCompile item;
        {
            std::unique_lock<std::mutex> lock(queue_mu_);
            queue_cv_.wait(lock, [&] {
                return queue_shutdown_ || ctx_.stop_requested.load(std::memory_order_acquire) ||
                       !compile_queue_.empty();
            });
            if (ctx_.stop_requested.load(std::memory_order_acquire)) {
                std::deque<PendingCompile> dropped;
                dropped.swap(compile_queue_);
                lock.unlock();
                for (auto& d : dropped) {
                    close_pending_item(d);
                    ctx_.inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
                }
                break;
            }
            if (compile_queue_.empty()) {
                if (queue_shutdown_) {
                    break;
                }
                continue;
            }
            item = std::move(compile_queue_.front());
            compile_queue_.pop_front();
        }
        {
            struct InflightGuard {
                PendingCompile& pending;
                CompileWorker& self;
                ~InflightGuard() {
                    CompileWorker::close_pending_item(pending);
                    self.ctx_.last_activity_ms.store(self.elapsed_since_start_ms(),
                                                     std::memory_order_release);
                    self.ctx_.inflight_compiles.fetch_sub(1, std::memory_order_acq_rel);
                }
            } inflight_guard{item, *this};
            DaemonCompileResp cresp;
            try {
                cresp = ctx_.handler(item.req);
            } catch (const std::exception& ex) {
                cresp.exit_code = 1;
                cresp.stderr_bytes =
                    std::string(tool_name) + ": daemon internal error: " + ex.what() + "\n";
            } catch (...) {
                cresp.exit_code = 1;
                cresp.stderr_bytes =
                    std::string(tool_name) + ": daemon internal error: unknown exception\n";
            }
            try {
                const uint64_t served =
                    ctx_.requests_served.fetch_add(1, std::memory_order_acq_rel) + 1;
                cresp.requests_served = served;
                cresp.rss_mib = daemon_current_rss_mib();
                cresp.cache_entries = ctx_.cache_count ? ctx_.cache_count() : 0;
                if (const auto body = encode_compile_resp(cresp)) {
                    if (const auto resp_bytes =
                            encode_daemon_frame(DaemonMsgType::CompileResp, *body)) {
#ifdef _WIN32
                        if (pipe_write_exact_overlapped(item.pipe, resp_bytes->data(),
                                                        resp_bytes->size(), 30000)) {
                            pipe_wait_client_close_bounded(item.pipe, 500);
                        }
#else
                        (void)fd_write_exact(item.client_fd, resp_bytes->data(),
                                             resp_bytes->size(), 30000);
#endif
                    }
                }
            } catch (...) { // NOLINT(bugprone-empty-catch): best-effort reply; InflightGuard
                            // cleans up
                // Best-effort reply; InflightGuard closes the handle and decrements inflight.
            }
        }
        try {
            if (!ctx_.stop_requested.load(std::memory_order_acquire) &&
                ctx_.check_rss_guardrail()) {
                ctx_.stop_requested.store(true, std::memory_order_release);
                queue_cv_.notify_all();
#ifdef _WIN32
                if (HANDLE ev = ctx_.stop_event.load(std::memory_order_acquire)) {
                    SetEvent(ev);
                }
#endif
            }
        } catch (...) { // NOLINT(bugprone-empty-catch): best-effort RSS check
        }
    }
}

} // namespace crux::daemon_internal
