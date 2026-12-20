#include "ffi/bind_c/Watchdog.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>

namespace Agni::bind_c {

Watchdog::Watchdog(unsigned seconds) {
  thread_ = std::thread([this, seconds] {
    std::unique_lock lock(mutex_);
    if (!condition_.wait_for(lock, std::chrono::seconds(seconds),
                             [this] { return done_; })) {
      std::cerr << "error: bind-c: libclang did not finish within " << seconds
                << " s (--timeout); nothing written\n";
      std::cerr.flush();
      std::_Exit(1);
    }
  });
}

Watchdog::~Watchdog() {
  {
    std::lock_guard lock(mutex_);
    done_ = true;
  }
  condition_.notify_all();
  thread_.join();
}

}  // namespace Agni::bind_c
