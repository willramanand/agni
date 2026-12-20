#ifndef AGNI_SRC_ANALYSIS_RESOLUTION_H_
#define AGNI_SRC_ANALYSIS_RESOLUTION_H_

#include <cstddef>
#include <optional>
#include <string>

#include "analysis/resolution_index.h"

namespace Agni {

struct Program;
struct Unit;
struct Function;
struct Structure;
struct Field;
struct Enumeration;
struct Constant;
struct TypeAlias;
// Declaration descriptions: `target`, `declaration` and `detail` are filled;
// the use site is not.
SymbolReference describe(const Unit& owner, const Function& function);
SymbolReference describe(const Unit& owner, const Structure& structure);
SymbolReference describe(const Unit& owner, const Structure& structure,
                         const Field& field);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration);
SymbolReference describe(const Unit& owner, const Enumeration& enumeration,
                         size_t variant);
SymbolReference describe(const Unit& owner, const Constant& constant);
// `type Name = target;`: hover shows the spelling as written and, when it
// differs, the resolved type.
SymbolReference describe(const Unit& owner, const TypeAlias& alias);
SymbolReference describe_module(const Unit& owner);
// Records every declaration of one checked unit (names, fields, variants,
// parameters).
void index_declarations(const Program& program, size_t unit,
                        ResolutionIndex& index);
// Resolves a type path exactly as the checker would inside `unit`; no
// diagnostics remain.
std::optional<SymbolReference> resolve_type_reference(Program& program,
                                                      size_t unit,
                                                      const std::string& name);

}  // namespace Agni

#endif  // AGNI_SRC_ANALYSIS_RESOLUTION_H_
