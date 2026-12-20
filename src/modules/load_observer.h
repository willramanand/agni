#ifndef AGNI_SRC_MODULES_LOAD_OBSERVER_H_
#define AGNI_SRC_MODULES_LOAD_OBSERVER_H_

#include <cstddef>
#include <string>

#include "support/StageTimer.hpp"

namespace Agni {

// Progress belongs to the serial walk. Timing scopes can also open on workers,
// so consult the calling thread's sink every time, never a captured main map.
struct LoadObserver {
  virtual void Begin(size_t loaded) = 0;
  virtual void Advance(const std::string& path) = 0;
  virtual void End() noexcept = 0;
  virtual StageMap* Timings() const noexcept = 0;

 protected:
  ~LoadObserver() = default;
};

class LoadProgress final {
 public:
  LoadProgress(LoadObserver& observer, size_t loaded) : observer_(observer) {
    observer_.Begin(loaded);
  }
  LoadProgress(const LoadProgress&) = delete;
  LoadProgress& operator=(const LoadProgress&) = delete;
  ~LoadProgress() { observer_.End(); }

 private:
  LoadObserver& observer_;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODULES_LOAD_OBSERVER_H_
