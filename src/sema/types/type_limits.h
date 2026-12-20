#ifndef AGNI_SRC_SEMA_TYPES_TYPE_LIMITS_H_
#define AGNI_SRC_SEMA_TYPES_TYPE_LIMITS_H_

#include <cstddef>
#include <string>

namespace crux {

struct Program;
// Total distinct name bytes charged to this check and earlier root checks.
size_t TypeNamesSpent(const Program& program);
std::string TypeNestingMessage();

}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_TYPE_LIMITS_H_
