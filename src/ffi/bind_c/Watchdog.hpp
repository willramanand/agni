#ifndef AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_
#define AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_

#include <condition_variable>
#include <mutex>
#include <thread>

namespace Agni::bind_c {

// R6a.9e slice 3 (D794): libclang has no cancellation and some hostile headers
// never finish parsing (tests/fuzz/bind_c/include_file_macro.h hangs clang
// itself). Past the budget the process exits 1 with a named error; nothing has
// been written yet (outputs are written after the watched section ends).
class Watchdog {
 public:
  explicit Watchdog(unsigned seconds);
  Watchdog(const Watchdog&) = delete;
  Watchdog& operator=(const Watchdog&) = delete;
  ~Watchdog();

 private:
  std::mutex mutex_;
  std::condition_variable condition_;
  std::thread thread_;
  bool done_ = false;
};

}  // namespace Agni::bind_c

#endif  // AGNI_SRC_FFI_BIND_C_WATCHDOG_HPP_
