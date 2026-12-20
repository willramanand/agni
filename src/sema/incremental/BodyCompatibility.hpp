#pragma once

#include <cstddef>
#include <vector>

namespace Agni
{

struct Module;
struct Source;
struct Token;
struct Unit;

// Compare declarations and the tokens outside editable plain bodies before
// mutating checked state. Only use the replacement indices on success.
auto IsBodyOnlyCompatible(const Unit& oldUnit, const Source& newSource, const Module& newModule,
                          const std::vector<Token>& newTokens, std::vector<size_t>& replaceableFnIndices) -> bool;

} // namespace Agni
