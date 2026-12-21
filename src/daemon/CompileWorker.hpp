#pragma once

#include "Daemon.hpp"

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

namespace Agni::DaemonInternal
{

inline constexpr size_t k_DaemonMaxQueuedCompiles = 12;

struct PendingCompile
{
#ifdef _WIN32
    HANDLE m_Pipe = INVALID_HANDLE_VALUE;
#else
    int m_ClientFd = -1;
#endif
    DaemonCompileReq m_Req;
};

struct CompileWorkerContext
{
    const DaemonCompileHandler& m_Handler;
    const DaemonCacheCountCallback& m_CacheCount;
    std::function<bool()> m_CheckRssGuardrail;
    std::chrono::steady_clock::time_point m_Started;
    std::atomic<int64_t>& m_LastActivityMs;
    std::atomic<uint64_t>& m_RequestsServed;
    std::atomic<uint32_t>& m_InflightCompiles;
    std::atomic<bool>& m_StopRequested;
#ifdef _WIN32
    std::atomic<HANDLE>& m_StopEvent;
#endif
};

// Dedicated serialized compile worker thread so STATUS and STOP requests answer immediately
// on the listener thread without ever blocking behind an active compile, while CompileReq
// execution remains strictly single-threaded per daemon process (zero shared-global races).
class CompileWorker
{
public:
    explicit CompileWorker(CompileWorkerContext ctx);
    ~CompileWorker();

    CompileWorker(const CompileWorker&) = delete;
    auto operator=(const CompileWorker&) -> CompileWorker& = delete;

    // Enqueues a compile request if below `daemon_max_queued_compiles`; on success takes
    // ownership of the pipe/fd in `item`.
    auto TryEnqueue(PendingCompile item) -> bool;
    auto CanEnqueue() -> bool;

    void Start();
    void StopAndJoin();

private:
    [[nodiscard]]
    auto ElapsedSinceStartMs() const -> int64_t;
    static void ClosePendingItem(PendingCompile& item);
    void Run();

    CompileWorkerContext m_Ctx;
    std::mutex m_QueueMu;
    std::condition_variable m_QueueCv;
    std::deque<PendingCompile> m_CompileQueue;
    bool m_QueueShutdown = false;
    std::thread m_Worker;
};

} // namespace Agni::DaemonInternal
