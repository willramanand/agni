#ifndef AGNI_SRC_SEMA_BODY_COMPLETION_H_
#define AGNI_SRC_SEMA_BODY_COMPLETION_H_

#include <cstddef>
#include <string>
#include <string_view>

namespace Agni {

struct Program;
struct Unit;
struct CompletionProbe;
struct Enumeration;
struct Type;
struct Expr;
class BindingScopes;
class BodySymbols;

// Only the first failed lookup of the probe identifier in the root unit
// contributes completion results. All other lookups leave the index alone.
CompletionProbe* OpenProbe(const Program& program, const Unit& unit,
                           std::string_view name);
void ProbeName(Program& program, Unit& unit, const BindingScopes& scopes,
               const BodySymbols& symbols, const std::string& name);
void ProbeMember(const Program& program, const Unit& unit, Type type,
                 const std::string& name);
void ProbeVariant(const Program& program, const Unit& unit,
                  const Enumeration& enumeration, const std::string& name);
void ProbeInitializer(const Program& program, const Unit& unit, const Expr& e,
                      size_t field);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_COMPLETION_H_
