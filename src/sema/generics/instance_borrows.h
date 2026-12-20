#ifndef AGNI_SRC_SEMA_GENERICS_INSTANCE_BORROWS_H_
#define AGNI_SRC_SEMA_GENERICS_INSTANCE_BORROWS_H_

#include <string>

namespace crux {

struct Program;
struct Type;
struct Structure;
struct Enumeration;

// A reference parameter can make individual instances borrow after
// substitution. A raw pointer never participates in that inference.
bool TemplateStoresRefParam(const Structure& structure);
bool TemplateStoresRefParam(const Enumeration& enumeration);
void ComputeInstanceBorrows(Structure& instance);
void ComputeInstanceBorrows(Enumeration& instance);
bool FieldLiterallyBorrows(const Program& program, const Type& type);
std::string BorrowedInstanceNote(const Program& program, const Type& type);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_GENERICS_INSTANCE_BORROWS_H_
