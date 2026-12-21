#pragma once

#include <string_view>
#include <unordered_set>
#include <vector>

namespace Agni
{

struct Diagnostic;
struct Function;
struct Program;
struct Unit;
struct UnitRules;

void DeadItems(const Unit& unit, UnitRules& rules, const std::unordered_set<const Function*>& conformanceFns);
void UnusedImports(const Program& program, const Unit& unit, UnitRules& rules);
auto IsStdFacadeUnit(const Unit& unit) -> bool;
void StdFacadeImports(const Unit& unit, const std::unordered_set<std::string_view>& facadeNames,
                      const std::unordered_set<std::string_view>& unitNames, std::vector<Diagnostic>& out);

} // namespace Agni
