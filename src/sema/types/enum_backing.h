#ifndef AGNI_SRC_SEMA_TYPES_ENUM_BACKING_H_
#define AGNI_SRC_SEMA_TYPES_ENUM_BACKING_H_

namespace crux {

struct Program;
struct Type;
struct Enumeration;
bool IsBackingInteger(const Type& type);
const Enumeration* BackedEnumeration(const Program& program, const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_TYPES_ENUM_BACKING_H_
