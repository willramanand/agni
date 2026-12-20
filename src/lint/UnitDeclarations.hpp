#pragma once

#include <string_view>
#include <unordered_set>
#include <vector>

namespace Agni {

struct Diagnostic;
struct Function;
struct Program;
struct Unit;
struct UnitRules;

void dead_items(const Unit& unit, UnitRules& rules,
                const std::unordered_set<const Function*>& conformance_fns);
void unused_imports(const Program& program, const Unit& unit, UnitRules& rules);
bool is_std_facade_unit(const Unit& unit);
void std_facade_imports(const Unit& unit, const std::unordered_set<std::string_view>& facade_names,
                        const std::unordered_set<std::string_view>& unit_names,
                        std::vector<Diagnostic>& out);

} // namespace Agni
