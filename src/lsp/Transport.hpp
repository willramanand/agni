#pragma once

// Transport: a reader thread frames stdin messages; the main thread owns all
// output.
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "lsp/Bounds.hpp"
#include "protocol/Json.hpp"

namespace Agni::Lsp
{
struct Frame
{
    std::string m_Body;
    bool m_Eof = false;
    std::string m_Fatal;
};
// What a frame counts against max_queued_bytes: its body plus a fixed
// per-message share, so a flood of empty frames is bounded too.
auto FrameCost(const Frame& frame) -> size_t;
// Frames stay charged from arrival until the server has dispatched them
// (release), not merely taken them: the server's own pending queue counts
// against the same bound, so the reader stops reading stdin while dispatch lags
// behind.
class Inbox
{
    std::mutex m_Mutex;
    std::condition_variable m_Ready, m_Room;
    std::deque<Frame> m_Frames;
    size_t m_Bytes = 0;
    bool m_Woken = false; // wake() since the last take

public:
    void Push(std::vector<Frame> batch)
    {
        std::unique_lock lock(m_Mutex);
        m_Room.wait(lock,
                    [&]
                    {
                        return m_Bytes < k_MaxQueuedBytes;
                    });
        for (auto& frame : batch)
        {
            m_Bytes += FrameCost(frame);
            m_Frames.push_back(std::move(frame));
        }
        m_Ready.notify_all();
    }
    // Moves every queued frame into `out`; with `wait`, first blocks until a
    // frame is queued, wake() was called or `deadline` (when set) passed.
    void Take(std::deque<Frame>& out, bool wait,
              std::optional<std::chrono::steady_clock::time_point> deadline = std::nullopt)
    {
        std::unique_lock lock(m_Mutex);
        const auto k_Arrived = [&]
        {
            return !m_Frames.empty() || m_Woken;
        };
        if (wait)
        {
            if (deadline)
            {
                m_Ready.wait_until(lock, *deadline, k_Arrived);
            }
            else
            {
                m_Ready.wait(lock, k_Arrived);
            }
            m_Woken = false; // only a waiting take consumes it: a wake is never lost
                             // before a wait
        }
        while (!m_Frames.empty())
        {
            out.push_back(std::move(m_Frames.front()));
            m_Frames.pop_front();
        }
    }
    // Ends a waiting take without a frame (the analysis worker finished a job).
    void Wake()
    {
        const std::lock_guard k_Lock(m_Mutex);
        m_Woken = true;
        m_Ready.notify_all();
    }
    // Returns the charge of frames the server has finished with.
    void Release(size_t cost)
    {
        const std::lock_guard k_Lock(m_Mutex);
        m_Bytes -= cost;
        m_Room.notify_all();
    }
};
// Moves every complete frame at the front of `buffer` into `batch`; returns the
// protocol error that ends the stream (empty: need more bytes).
auto TakeFrames(std::string& buffer, std::vector<Frame>& batch) -> std::string;
void ReadMessages(Inbox& inbox);
// Test seam (tests/fuzz/fuzz_lsp.cpp): when set, outgoing message bodies, log
// lines and the exceptions the dispatch loop turns into internal-error
// responses go here instead of stdout / stderr. The language server itself
// never sets them.
struct TransportHooks
{
    void (*m_Output)(const std::string& body) = nullptr;
    void (*m_Log)(const std::string& line) = nullptr;
    void (*m_InternalError)(const std::string& what) = nullptr;
};
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables) -- Public fuzz seam (tests/fuzz/fuzz_lsp.cpp).
extern TransportHooks g_TransportHooks;
void Send(const Agni::Protocol::Json& message);
void Log(const std::string& message);
} // namespace Agni::Lsp
