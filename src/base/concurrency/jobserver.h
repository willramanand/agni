#ifndef AGNI_SRC_BASE_CONCURRENCY_JOBSERVER_H_
#define AGNI_SRC_BASE_CONCURRENCY_JOBSERVER_H_

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace crux {

// Kernel-reclaimable per-slot file-lock jobserver (`LockFileEx` on Windows,
// `flock` on POSIX). Holding threads/processes acquire up to `wanted` exclusive
// non-blocking locks on `slot-<k>.lock` files; abnormal termination (`SIGKILL`,
// `TerminateProcess`, crash) lets the OS kernel reclaim every lock immediately
// without leaking slots.
class Jobserver {
 public:
  Jobserver(std::filesystem::path dir, std::size_t capacity,
            bool custom_cap = false);
  ~Jobserver();
  Jobserver(const Jobserver&) = delete;
  Jobserver& operator=(const Jobserver&) = delete;

  std::size_t Capacity() const noexcept;
  bool Enabled() const noexcept;
  bool CustomCapacity() const noexcept;
  std::optional<std::size_t> TryAcquireOne();
  void ReleaseOne(std::size_t slot);

 private:
  friend class JobserverSlot;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

class JobserverSlot {
 public:
  explicit JobserverSlot(std::size_t wanted);
  JobserverSlot(Jobserver& server, std::size_t wanted);
  ~JobserverSlot();
  JobserverSlot(const JobserverSlot&) = delete;
  JobserverSlot& operator=(const JobserverSlot&) = delete;

  std::size_t Count() const noexcept;

 private:
  Jobserver* server_ = nullptr;
  std::vector<std::size_t> held_;
  std::size_t fallback_count_ = 0;
};

Jobserver& DefaultJobserver();

}  // namespace crux

#endif  // AGNI_SRC_BASE_CONCURRENCY_JOBSERVER_H_
