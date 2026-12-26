#include "daemon/CompileWorker.hpp"

#include "daemon/DaemonCache.hpp"
#include "daemon/Transport.hpp"

#include <string>
#include <utility>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace Agni::DaemonInternal
{

CompileWorker::CompileWorker(CompileWorkerContext ctx) : m_Ctx(std::move(ctx))
{
}

CompileWorker::~CompileWorker()
{
    StopAndJoin();
}

auto CompileWorker::ElapsedSinceStartMs() const -> int64_t
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - m_Ctx.m_Started)
        .count();
}

void CompileWorker::ClosePendingItem(PendingCompile& item)
{
#ifdef _WIN32
    if (item.m_Pipe != INVALID_HANDLE_VALUE)
    {
        DisconnectNamedPipe(item.m_Pipe);
        CloseHandle(item.m_Pipe);
        item.m_Pipe = INVALID_HANDLE_VALUE;
    }
#else
    if (item.m_ClientFd >= 0)
    {
        ::close(item.m_ClientFd);
        item.m_ClientFd = -1;
    }
#endif
}

auto CompileWorker::CanEnqueue() -> bool
{
    const std::lock_guard<std::mutex> k_Lock(m_QueueMu);
    return m_CompileQueue.size() < k_DaemonMaxQueuedCompiles;
}

auto CompileWorker::TryEnqueue(PendingCompile item) -> bool
{
    bool queued = false;
    {
        const std::lock_guard<std::mutex> k_Lock(m_QueueMu);
        if (m_CompileQueue.size() < k_DaemonMaxQueuedCompiles)
        {
            m_CompileQueue.push_back(std::move(item));
            m_Ctx.m_LastActivityMs.store(ElapsedSinceStartMs(), std::memory_order_release);
            m_Ctx.m_InflightCompiles.fetch_add(1, std::memory_order_acq_rel);
            queued = true;
        }
    }
    if (queued)
    {
        m_QueueCv.notify_one();
    }
    return queued;
}

void CompileWorker::Start()
{
    m_Worker = std::thread(
        [this]()
        {
            Run();
        });
}

void CompileWorker::StopAndJoin()
{
    if (m_Worker.joinable())
    {
        DaemonNoteRequestCancelled();
    }
    std::deque<PendingCompile> leftover;
    {
        const std::lock_guard<std::mutex> k_Lock(m_QueueMu);
        m_QueueShutdown = true;
        leftover.swap(m_CompileQueue);
    }
    m_QueueCv.notify_all();
    for (auto& item : leftover)
    {
        ClosePendingItem(item);
        m_Ctx.m_InflightCompiles.fetch_sub(1, std::memory_order_acq_rel);
    }
    if (m_Worker.joinable())
    {
        m_Worker.join();
    }
}

void CompileWorker::Run()
{
    for (;;)
    {
        PendingCompile item;
        {
            std::unique_lock<std::mutex> lock(m_QueueMu);
            m_QueueCv.wait(lock,
                           [&]
                           {
                               return m_QueueShutdown || m_Ctx.m_StopRequested.load(std::memory_order_acquire) ||
                                      !m_CompileQueue.empty();
                           });
            if (m_Ctx.m_StopRequested.load(std::memory_order_acquire))
            {
                std::deque<PendingCompile> dropped;
                dropped.swap(m_CompileQueue);
                lock.unlock();
                for (auto& d : dropped)
                {
                    ClosePendingItem(d);
                    m_Ctx.m_InflightCompiles.fetch_sub(1, std::memory_order_acq_rel);
                }
                break;
            }
            if (m_CompileQueue.empty())
            {
                if (m_QueueShutdown)
                {
                    break;
                }
                continue;
            }
            item = std::move(m_CompileQueue.front());
            m_CompileQueue.pop_front();
        }
        {
            struct InflightGuard
            {
                PendingCompile& m_Pending;
                CompileWorker& m_Self;
                ~InflightGuard()
                {
                    CompileWorker::ClosePendingItem(m_Pending);
                    m_Self.m_Ctx.m_LastActivityMs.store(m_Self.ElapsedSinceStartMs(), std::memory_order_release);
                    m_Self.m_Ctx.m_InflightCompiles.fetch_sub(1, std::memory_order_acq_rel);
                }
            } const k_InflightGuard{item, *this};
            if (m_Ctx.m_StopRequested.load(std::memory_order_acquire))
            {
                DaemonNoteRequestCancelled();
                DaemonClearTransientBytes();
                break;
            }
            DaemonCompileResp cresp = m_Ctx.m_Handler(item.m_Req);
            const uint64_t k_Served = m_Ctx.m_RequestsServed.fetch_add(1, std::memory_order_acq_rel) + 1;
            cresp.m_RequestsServed = k_Served;
            cresp.m_RssMib = DaemonCurrentRssMib();
            cresp.m_CacheEntries = m_Ctx.m_CacheCount ? m_Ctx.m_CacheCount() : 0;
            if (const auto k_Body = EncodeCompileResp(cresp))
            {
                if (const auto k_RespBytes = EncodeDaemonFrame(DaemonMsgType::CompileResp, *k_Body))
                {
#ifdef _WIN32
                    if (PipeWriteExactOverlapped(item.m_Pipe, k_RespBytes->data(), k_RespBytes->size(), 30000))
                    {
                        PipeWaitClientCloseBounded(item.m_Pipe, 500);
                    }
#else
                    (void)FdWriteExact(item.m_ClientFd, k_RespBytes->data(), k_RespBytes->size(), 30000);
#endif
                }
            }
        }
        DaemonClearTransientBytes();
        if (!m_Ctx.m_StopRequested.load(std::memory_order_acquire))
        {
            DaemonSetRequestCancelled(false);
        }
        DaemonTrimCachesIfNeeded(false);
        if (!m_Ctx.m_StopRequested.load(std::memory_order_acquire) && m_Ctx.m_CheckRssGuardrail())
        {
            m_Ctx.m_StopRequested.store(true, std::memory_order_release);
            m_QueueCv.notify_all();
#ifdef _WIN32
            if (HANDLE ev = m_Ctx.m_StopEvent.load(std::memory_order_acquire))
            {
                SetEvent(ev);
            }
#endif
        }
    }
}

} // namespace Agni::DaemonInternal
