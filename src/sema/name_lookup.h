#ifndef AGNI_SRC_SEMA_NAME_LOOKUP_H_
#define AGNI_SRC_SEMA_NAME_LOOKUP_H_

#include <cstddef>
#include <optional>
#include <string>

namespace crux {

struct Program;
struct Unit;
// The unit a module-path prefix names from `unit` (checker exact_module, shared
// with the LSP): this module's logical name, an import alias or an import path;
// null = none. Interface bounds and impl interfaces resolve through it only
// (interfaces are not importable by symbol, E0110).
const Unit* exact_unit(const Program& program, const Unit& unit,
                       const std::string& prefix);

// Internal qualifier for an alias target whose unit is hidden from source.
std::string HiddenUnitPrefix(size_t index);
std::optional<size_t> HiddenUnitIndex(const std::string& prefix);

}  // namespace crux

#endif  // AGNI_SRC_SEMA_NAME_LOOKUP_H_
