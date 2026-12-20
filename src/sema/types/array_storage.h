#ifndef AGNI_SRC_SEMA_TYPES_ARRAY_STORAGE_H_
#define AGNI_SRC_SEMA_TYPES_ARRAY_STORAGE_H_

#include <utility>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Source;
struct Type;

// Uninit<T[N]> provides storage without constructing or dropping a linear
// element. Nested resolution inherits the outer permission.
class UninitLinearArrayScope {
 public:
  explicit UninitLinearArrayScope(bool enable)
      : saved_(std::exchange(enabled, enabled || enable)) {}
  UninitLinearArrayScope(const UninitLinearArrayScope&) = delete;
  UninitLinearArrayScope& operator=(const UninitLinearArrayScope&) = delete;
  ~UninitLinearArrayScope() { enabled = saved_; }
  static bool Enabled() { return enabled; }

 private:
  inline static thread_local bool enabled = false;
  bool saved_;
};

bool HoldsLinearParameter(const Program& program, const Type& type);
void RejectLinearArrays(const Program& program, Source& source,
                        const Type& type, Span span);
void CheckFieldArrays(const Program& program, Source& source, const Type& type,
                      Span span);
void ValidateArrayStorage(const Program& program, Source& source,
                          const Type& type, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_ARRAY_STORAGE_H_
