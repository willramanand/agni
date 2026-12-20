#ifndef AGNI_SRC_SEMA_BODY_CLOSURE_SCOPE_H_
#define AGNI_SRC_SEMA_BODY_CLOSURE_SCOPE_H_

#include <memory>

namespace crux {

struct FunctionContext;

// Keep nested checks off the call stack. Allocate the new state before
// touching the outer function so an allocation failure changes nothing.
class ClosureScope {
 public:
  explicit ClosureScope(FunctionContext& context);
  ClosureScope(const ClosureScope&) = delete;
  ClosureScope& operator=(const ClosureScope&) = delete;
  ~ClosureScope();

 private:
  void Exchange() noexcept;
  FunctionContext& active_;
  std::unique_ptr<FunctionContext> saved_;
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_CLOSURE_SCOPE_H_
