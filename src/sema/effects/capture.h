#ifndef AGNI_SRC_SEMA_EFFECTS_CAPTURE_H_
#define AGNI_SRC_SEMA_EFFECTS_CAPTURE_H_

#include <optional>

#include "sema/effects/record.h"

namespace crux {

struct Program;
struct BodySummaries;
struct BodyCheckContext;

// Nested operations contribute to the outer registry delta. Only the
// outermost eligible scope can record an effect. Replay records none.
class EffectCaptureScope {
 public:
  explicit EffectCaptureScope(const Program& program);
  ~EffectCaptureScope();
  EffectCaptureScope(const EffectCaptureScope&) = delete;
  EffectCaptureScope& operator=(const EffectCaptureScope&) = delete;
  std::optional<EffectRecorder> Recorder() const;

 private:
  const Program& program_;
  BodySummaries* summaries_ = nullptr;
  BodyCheckContext* ctx_ = nullptr;
  bool entered_ = false;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_EFFECTS_CAPTURE_H_
