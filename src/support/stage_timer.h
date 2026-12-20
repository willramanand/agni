#ifndef AGNI_SRC_SUPPORT_STAGE_TIMER_H_
#define AGNI_SRC_SUPPORT_STAGE_TIMER_H_

#include <chrono>
#include <map>
#include <string>
#include <utility>

namespace crux {

using StageMap = std::map<std::string, double>;

// Adds the time from construction to Stop() (or destruction) to `name` in the
// supplied map. Repeated scopes of one name sum (one per loaded module, say).
class StageTimer {
 public:
  StageTimer(StageMap* stages, std::string name)
      : stages_(stages), name_(std::move(name)) {
    if (stages_) {
      start_ = std::chrono::steady_clock::now();
    }
  }
  StageTimer(const StageTimer&) = delete;
  StageTimer& operator=(const StageTimer&) = delete;
  ~StageTimer() {
    try {
      Stop();
    } catch (...) {
      stages_ = nullptr;  // out of memory while timing: drop this sample, never
                          // throw here
    }
  }
  void Stop() {
    if (stages_) {
      (*stages_)[name_] += std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - start_)
                               .count();
      stages_ = nullptr;
    }
  }

 private:
  StageMap* stages_;
  std::string name_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace crux

#endif  // AGNI_SRC_SUPPORT_STAGE_TIMER_H_
