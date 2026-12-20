// Nested stage timers for --timings (history.md#fast-builds-p2 a0): the frontend (loader, checker
// phases) adds to the stage map of the build that set `active_stages`; header-only, so the frontend
// library stays free of the noop / driver code. No active map (LSP, tests) = no clock read.
#pragma once

#include <string>
#include <utility>

#include "support/StageTimer.hpp"

namespace Agni {
// The stage map of the build running on this thread; set by Agni for the frontend only (the
// codegen pool reports through its own outcome fields).
inline thread_local StageMap* active_stages = nullptr;

// The driver binds ambient timers at scope entry on the calling thread.
class StageScope {
  public:
    explicit StageScope(std::string name) : timer_(active_stages, std::move(name)) {}
    void stop() {
        timer_.Stop();
    }

  private:
    StageTimer timer_;
};
} // namespace Agni
