#ifndef AGNI_SRC_SEMA_LINEAR_H_
#define AGNI_SRC_SEMA_LINEAR_H_

#include <string>

namespace crux {

struct Program;
struct Type;
// DF.4a (E0208): how to end a value of `type`, which holds a linear value:
// names the first linear type inside it and its consumers (`; consume it by
// moving it, or with L.finish`).
std::string linear_consume_hint(const Program& program, const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_LINEAR_H_
