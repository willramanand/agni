#pragma once

#include <cstddef>
#include <optional>
#include <string>

namespace Agni
{

struct Program;
struct Unit;
// The unit a module-path prefix names from `unit` (checker exact_module, shared
// with the LSP): this module's logical name, an import alias or an import path;
// null = none. Interface bounds and impl interfaces resolve through it only
// (interfaces are not importable by symbol, E0110).
auto ExactUnit(const Program& program, const Unit& unit, const std::string& prefix) -> const Unit*;

// Internal qualifier for an alias target whose unit is hidden from source.
auto HiddenUnitPrefix(size_t index) -> std::string;
auto HiddenUnitIndex(const std::string& prefix) -> std::optional<size_t>;

} // namespace Agni
