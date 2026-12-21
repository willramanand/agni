#pragma once

#include <unordered_set>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

struct Function;
struct Program;
struct SourceIndex;
struct Unit;
struct UnitRules;

void CheckApiStandardUnit(const Program& program, const Unit& unit, UnitRules& rules, const SourceIndex& index,
                          const std::unordered_set<const Function*>& conformanceFns,
                          const std::vector<Span>& mergedInactive);

} // namespace Agni
