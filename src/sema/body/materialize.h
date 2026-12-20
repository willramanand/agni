#ifndef AGNI_SRC_SEMA_BODY_MATERIALIZE_H_
#define AGNI_SRC_SEMA_BODY_MATERIALIZE_H_

#include <cstddef>
#include <vector>

namespace Agni {

struct Program;
struct Unit;
struct DeferredInstanceRequest;

// Serial phase between worker waves. Take fresh marks for every request,
// reusing the same storage across all rounds in this batch.
class InstanceMaterializer {
 public:
  explicit InstanceMaterializer(Program& program);
  // Called under the requesting unit's arena. A failed or diagnostic-producing
  // request is retried in the ordinary body pass at its original position.
  bool Try(Unit& unit, const DeferredInstanceRequest& request);

 private:
  Program& program_;
  std::vector<size_t> diagnostic_marks_;
  std::vector<size_t> warning_marks_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_MATERIALIZE_H_
