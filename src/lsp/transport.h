#ifndef AGNI_SRC_LSP_TRANSPORT_H_
#define AGNI_SRC_LSP_TRANSPORT_H_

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

#include "lsp/bounds.h"
#include "protocol/Json.hpp"

namespace crux::lsp {
struct Frame {
  std::string body;
  bool eof = false;
  std::string fatal;
};
// What a frame counts against max_queued_bytes: its body plus a fixed
// per-message share, so a flood of empty frames is bounded too.
size_t FrameCost(const Frame& frame);
// Frames stay charged from arrival until the server has dispatched them
// (release), not merely taken them: the server's own pending queue counts
// against the same bound, so the reader stops reading stdin while dispatch lags
// behind.
class Inbox {
  std::mutex mutex_;
  std::condition_variable ready_, room_;
  std::deque<Frame> frames_;
  size_t bytes_ = 0;
  bool woken_ = false;  // wake() since the last take

 public:
  void Push(std::vector<Frame> batch) {
    std::unique_lock lock(mutex_);
    room_.wait(lock, [&] { return bytes_ < kMaxQueuedBytes; });
    for (auto& frame : batch) {
      bytes_ += FrameCost(frame);
      frames_.push_back(std::move(frame));
    }
    ready_.notify_all();
  }
  // Moves every queued frame into `out`; with `wait`, first blocks until a
  // frame is queued, wake() was called or `deadline` (when set) passed.
  void Take(std::deque<Frame>& out, bool wait,
            std::optional<std::chrono::steady_clock::time_point> deadline =
                std::nullopt) {
    std::unique_lock lock(mutex_);
    const auto arrived = [&] { return !frames_.empty() || woken_; };
    if (wait) {
      if (deadline) {
        ready_.wait_until(lock, *deadline, arrived);
      } else {
        ready_.wait(lock, arrived);
      }
      woken_ = false;  // only a waiting take consumes it: a wake is never lost
                       // before a wait
    }
    while (!frames_.empty()) {
      out.push_back(std::move(frames_.front()));
      frames_.pop_front();
    }
  }
  // Ends a waiting take without a frame (the analysis worker finished a job).
  void Wake() {
    std::lock_guard lock(mutex_);
    woken_ = true;
    ready_.notify_all();
  }
  // Returns the charge of frames the server has finished with.
  void Release(size_t cost) {
    std::lock_guard lock(mutex_);
    bytes_ -= cost;
    room_.notify_all();
  }
};
// Moves every complete frame at the front of `buffer` into `batch`; returns the
// protocol error that ends the stream (empty: need more bytes).
std::string TakeFrames(std::string& buffer, std::vector<Frame>& batch);
void ReadMessages(Inbox& inbox);
// Test seam (tests/fuzz/fuzz_lsp.cpp): when set, outgoing message bodies, log
// lines and the exceptions the dispatch loop turns into internal-error
// responses go here instead of stdout / stderr. The language server itself
// never sets them.
struct TransportHooks {
  void (*output)(const std::string& body) = nullptr;
  void (*log)(const std::string& line) = nullptr;
  void (*internal_error)(const std::string& what) = nullptr;
};
extern TransportHooks transport_hooks;
void Send(const Agni::Protocol::Json& message);
void Log(const std::string& message);
}  // namespace crux::lsp

#endif  // AGNI_SRC_LSP_TRANSPORT_H_
