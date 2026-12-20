#pragma once

#include "daemon.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace Agni::daemon_internal {

inline constexpr size_t daemon_max_queued_compiles = 12;

struct PendingCompile {
#ifdef _WIN32
    HANDLE pipe = INVALID_HANDLE_VALUE;
#else
    int client_fd = -1;
#endif
    DaemonCompileReq req;
};

struct CompileWorkerContext {
    const DaemonCompileHandler& handler;
    const DaemonCacheCountCallback& cache_count;
    std::function<bool()> check_rss_guardrail;
    std::chrono::steady_clock::time_point started;
    std::atomic<int64_t>& last_activity_ms;
    std::atomic<uint64_t>& requests_served;
    std::atomic<uint32_t>& inflight_compiles;
    std::atomic<bool>& stop_requested;
#ifdef _WIN32
    std::atomic<HANDLE>& stop_event;
#endif
};

// Dedicated serialized compile worker thread so STATUS and STOP requests answer immediately
// on the listener thread without ever blocking behind an active compile, while CompileReq
// execution remains strictly single-threaded per daemon process (zero shared-global races).
class CompileWorker {
  public:
    explicit CompileWorker(CompileWorkerContext ctx);
    ~CompileWorker();

    CompileWorker(const CompileWorker&) = delete;
    CompileWorker& operator=(const CompileWorker&) = delete;

    // Enqueues a compile request if below `daemon_max_queued_compiles`; on success takes
    // ownership of the pipe/fd in `item`.
    bool try_enqueue(PendingCompile item);
    bool can_enqueue();

    void start();
    void stop_and_join();

  private:
    int64_t elapsed_since_start_ms() const;
    static void close_pending_item(PendingCompile& item);
    void run();

    CompileWorkerContext ctx_;
    std::mutex queue_mu_;
    std::condition_variable queue_cv_;
    std::deque<PendingCompile> compile_queue_;
    bool queue_shutdown_ = false;
    std::thread worker_;
};

} // namespace Agni::daemon_internal
