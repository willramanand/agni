#pragma once

#include "source/Span.hpp"

#include <unordered_set>
#include <vector>

namespace Agni {

struct Diagnostic;
struct Function;
struct Program;
struct SourceIndex;
struct Unit;

void unsafe_marker_safety(const Unit& unit, const SourceIndex& index,
                          const std::vector<Span>& merged_inactive, std::vector<Diagnostic>& out);
void redundant_marker_overrides(const Unit& unit, std::vector<Diagnostic>& out);
void check_redundant_from_unit(const Unit& unit, std::vector<Diagnostic>& out);
void check_deref_shadow_unit(const Program& program, const Unit& unit,
                             const std::unordered_set<const Function*>& conformance_fns,
                             std::vector<Diagnostic>& out);

} // namespace Agni
