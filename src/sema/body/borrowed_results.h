#ifndef AGNI_SRC_SEMA_BODY_BORROWED_RESULTS_H_
#define AGNI_SRC_SEMA_BODY_BORROWED_RESULTS_H_

#include "source/Span.hpp"

namespace Agni {

struct Type;
struct Program;
struct Function;
struct Source;
bool ReferencesBorrowing(const Type& type);
bool IsDeferredParamRefResult(const Function& function);
void ValidateInstantiatedBorrowResult(const Program& program, Source& source,
                                      Span span, const Function& function,
                                      const Type& result);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_BORROWED_RESULTS_H_
