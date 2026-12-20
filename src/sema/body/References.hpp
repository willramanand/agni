#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Unit;
struct Source;
struct SymbolReference;
// Use first declaration order even while indexing unresolved modules.
auto FindUnitByModule(const Program& program, const std::string& moduleName) -> const Unit*;
auto IndexLink(const Program& program, const Source& s, Span use, SymbolReference target) -> std::optional<size_t>;

} // namespace Agni
