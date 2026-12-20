#ifndef AGNI_SRC_SEMA_TYPES_VOID_RESULT_H_
#define AGNI_SRC_SEMA_TYPES_VOID_RESULT_H_

#include <utility>

#include "model/generic_param.h"
#include "source/span.h"

namespace crux {

struct Program;
struct Source;

// A generic result can require storage several fields into another unit's
// template. Keep the caller available only while substituting that result. A
// bare void result, including a scope body that returns nothing, needs no such
// storage.
struct VoidResultUse {
  static inline thread_local const VoidResultUse* current = nullptr;
  const Program& program;
  Source& caller;
  Span use;
  const GenericParam* callback;
  const Source* declaration;
  const VoidResultUse* previous;

  VoidResultUse(const Program& p, Source& source, Span span,
                const GenericParam* param, const Source* owner)
      : program(p),
        caller(source),
        use(span),
        callback(param),
        declaration(owner),
        previous(std::exchange(current, this)) {}
  VoidResultUse(const VoidResultUse&) = delete;
  VoidResultUse& operator=(const VoidResultUse&) = delete;
  ~VoidResultUse() { current = previous; }

  [[noreturn]] static void Fail(const Program& program, Source& source,
                                Span span, ValueRequirement::Kind kind);
};

}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_VOID_RESULT_H_
