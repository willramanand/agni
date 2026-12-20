#ifndef AGNI_SRC_SEMA_BODY_DECLARATION_OWNER_H_
#define AGNI_SRC_SEMA_BODY_DECLARATION_OWNER_H_

namespace crux {

struct Program;
struct Unit;
struct Function;
struct Constant;

// Consult the active declaration index for functions. The unindexed path
// requires the exact declaration in its module's storage, never just its name.
const Unit* FindDeclarationOwner(const Program& program,
                                 const Function& declaration);
const Unit* FindDeclarationOwner(const Program& program,
                                 const Constant& declaration);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_BODY_DECLARATION_OWNER_H_
