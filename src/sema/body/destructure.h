#ifndef AGNI_SRC_SEMA_BODY_DESTRUCTURE_H_
#define AGNI_SRC_SEMA_BODY_DESTRUCTURE_H_

namespace Agni {

struct Program;
struct Unit;
struct Source;
struct Stmt;
class BindingScopes;
void CheckDestructure(Program& program, Unit& unit, Source& source,
                      const BindingScopes& scopes, const Stmt& statement);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_DESTRUCTURE_H_
