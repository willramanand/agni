#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Unit;
struct Source;
struct SymbolReference;
// Use first declaration order even while indexing unresolved modules.
const Unit* FindUnitByModule(const Program& program, const std::string& name);
std::optional<size_t> IndexLink(Program& program, const Source& source,
                                Span use, SymbolReference target);

}  // namespace Agni
