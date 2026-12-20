#include "base/concurrency/worker_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <vector>

#include "base/concurrency/jobserver.h"
#include "base/concurrency/worker_limits.h"
#include "platform/crash.h"
#include "stack.hpp"

namespace crux {

namespace {
thread_local bool in_pool_task = false;

struct PoolTaskGuard {
  bool previous;
  PoolTaskGuard() : previous(in_pool_task) { in_pool_task = true; }
  ~PoolTaskGuard() { in_pool_task = previous; }
};
struct SlotLease {
  Jobserver& server;
  std::optional<size_t> slot;
  explicit SlotLease(Jobserver& s) noexcept : server(s) {}
  ~SlotLease() {
    if (slot) {
      server.ReleaseOne(*slot);
    }
  }
  SlotLease(const SlotLease&) = delete;
  SlotLease& operator=(const SlotLease&) = delete;
};

std::vector<std::exception_ptr> RunPoolImpl(
    bool frontend_stack, bool bypass_jobserver, size_t workers, size_t count,
    const std::function<bool(size_t)>& task) {
  std::vector<std::exception_ptr> errors(count);
  std::atomic<size_t> next{0};
  // Lowest failed index so far (SIZE_MAX: none); only ever lowered.
  std::atomic<size_t> lowest_failed{SIZE_MAX};
  const auto fail = [&](size_t index) {
    size_t seen = lowest_failed.load();
    while (index < seen && !lowest_failed.compare_exchange_weak(seen, index)) {
    }
  };
  const auto drain = [&] {
    for (;;) {
      const size_t index = next.fetch_add(1);
      // Indexes come in increasing order and lowest_failed only falls, so once
      // past it every later index is too.
      if (index >= count || index > lowest_failed.load()) {
        return;
      }
      bool ok = false;
      try {
        ok = task(index);
      } catch (...) {
        errors[index] = std::current_exception();
      }
      if (!ok) {
        fail(index);
      }
    }
  };
  const size_t requested = std::min(workers, count);
  if (requested <= 1 || in_pool_task) {
    drain();
    return errors;
  }
  Jobserver& server = DefaultJobserver();
  // Respect explicit `-j N` unless AGNI_MAX_GLOBAL_JOBS / CRUX_MAX_GLOBAL_JOBS
  // was explicitly set; internal selftests can also pass bypass_jobserver=true.
  const bool explicit_user_jobs = HasExplicitJobs();
  const bool throttle = !bypass_jobserver && server.Enabled() &&
                        (!explicit_user_jobs || server.CustomCapacity());
  if (!throttle) {
    const std::function<void(size_t)> worker = [&](size_t) {
      const CrashGuard::ThreadScope scope;
      const PoolTaskGuard task_guard;
      drain();
    };
    const size_t started = frontend_stack
                               ? run_on_frontend_threads(requested, worker)
                               : run_on_worker_threads(requested, worker);
    if (started == 0) {
      drain();
    }
    return errors;
  }

  // Dynamic per-worker jobserver acquisition with a single-poller waiter queue:
  // worker 0 always runs (implicit forward-progress slot) and tries best-effort
  // slot accounting; among workers 1..requested-1, at most one worker polls
  // `TryAcquireOne()` with exponential backoff (2ms -> 4ms -> 8ms -> 16ms ->
  // 32ms) while all other waiters sleep on `wait_cv` at 0% CPU. On acquiring a
  // slot, the poller immediately notifies one sleeping waiter to cascade-claim
  // any remaining free slots or take over polling.
  std::mutex wait_mutex;
  std::condition_variable wait_cv;
  bool poller_active = false;
  std::atomic<bool> batch_done{false};
  const auto work_finished = [&]() noexcept {
    if (batch_done.load(std::memory_order_acquire)) {
      return true;
    }
    const size_t cur = next.load(std::memory_order_relaxed);
    const size_t fail_at = lowest_failed.load(std::memory_order_relaxed);
    return cur >= count || cur > fail_at;
  };
  const auto finish_notify = [&] {
    {
      std::lock_guard lock(wait_mutex);
      batch_done.store(true, std::memory_order_release);
    }
    wait_cv.notify_all();
  };
  // Reserve worker 0's best-effort slot before waking workers 1..requested-1 so
  // extra workers cannot claim all `cap` slots before worker 0 starts (which
  // would let `cap + 1` workers run concurrently in this process). Worker 0
  // takes ownership of the lease and releases it as soon as it finishes
  // draining; if no thread starts (started == 0), the calling thread releases
  // it after the serial fallback.
  SlotLease worker0_lease(server);
  worker0_lease.slot = server.TryAcquireOne();
  const std::function<void(size_t)> worker = [&](size_t worker_index) {
    const CrashGuard::ThreadScope scope;
    const PoolTaskGuard task_guard;
    SlotLease lease(server);
    if (worker_index == 0) {
      lease.slot = worker0_lease.slot;
      worker0_lease.slot.reset();
      drain();
      finish_notify();
      return;
    }
    {
      std::unique_lock lock(wait_mutex);
      wait_cv.wait(lock, [&] { return work_finished() || !poller_active; });
      if (work_finished()) {
        return;
      }
      poller_active = true;
    }
    unsigned wait_ms = 2;
    while (!work_finished()) {
      lease.slot = server.TryAcquireOne();
      if (lease.slot) {
        {
          std::lock_guard lock(wait_mutex);
          poller_active = false;
        }
        wait_cv.notify_one();
        drain();
        finish_notify();
        return;
      }
      std::unique_lock lock(wait_mutex);
      wait_cv.wait_for(lock, std::chrono::milliseconds(wait_ms),
                       [&] { return work_finished(); });
      wait_ms = std::min<unsigned>(wait_ms * 2, 32);
    }
    {
      std::lock_guard lock(wait_mutex);
      poller_active = false;
    }
    wait_cv.notify_all();
  };
  const size_t started = frontend_stack
                             ? run_on_frontend_threads(requested, worker)
                             : run_on_worker_threads(requested, worker);
  if (started == 0) {
    // No thread could start (constrained host, or the stack-thread fault): the
    // calling thread does all the work, still in index order.
    drain();
  }
  return errors;
}

}  // namespace
std::vector<std::exception_ptr> RunPool(
    size_t workers, size_t count, const std::function<bool(size_t)>& task) {
  return RunPoolImpl(false, false, workers, count, task);
}

std::vector<std::exception_ptr> RunFrontendPool(
    size_t workers, size_t count, const std::function<bool(size_t)>& task) {
  return RunPoolImpl(true, false, workers, count, task);
}

std::vector<std::exception_ptr> RunPoolUnthrottled(
    size_t workers, size_t count, const std::function<bool(size_t)>& task) {
  return RunPoolImpl(false, true, workers, count, task);
}

}  // namespace crux
