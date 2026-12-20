#pragma once

namespace Agni {

struct Program;
struct Unit;
struct Source;
struct Stmt;
class BindingScopes;
void CheckDestructure(Program& program, Unit& unit, Source& source,
                      const BindingScopes& scopes, const Stmt& statement);

}  // namespace Agni
