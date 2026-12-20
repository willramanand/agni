#ifndef AGNI_SRC_SEMA_GENERICS_CALLABLE_BOUNDS_H_
#define AGNI_SRC_SEMA_GENERICS_CALLABLE_BOUNDS_H_

#include <optional>

#include "model/Type.hpp"

namespace Agni {

struct Function;
struct GenericParam;
struct Program;
struct FnConformance {
  Type signature;  // as a native `fn(A): R` pointer type
  bool mutable_body = false;
  bool once_body = false;
  const Function* literal = nullptr;
};

// A generic async closure may require constructing its operation type.
std::optional<FnConformance> ClosureFnConformance(Program& program,
                                                  const Type& argument);
bool SatisfiesFnBound(Program& program, const GenericParam& p, const Type& sig,
                      const Type& argument, const GenericParam* own = nullptr);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_GENERICS_CALLABLE_BOUNDS_H_
