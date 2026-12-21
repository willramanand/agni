#pragma once

#include "source/Span.hpp"

#include <unordered_set>
#include <vector>

namespace Agni
{

struct Diagnostic;
struct Function;
struct Program;
struct SourceIndex;
struct Unit;

void UnsafeMarkerSafety(const Unit& unit, const SourceIndex& index, const std::vector<Span>& mergedInactive,
                        std::vector<Diagnostic>& out);
void RedundantMarkerOverrides(const Unit& unit, std::vector<Diagnostic>& out);
void CheckRedundantFromUnit(const Unit& unit, std::vector<Diagnostic>& out);
void CheckDerefShadowUnit(const Program& program, const Unit& unit,
                          const std::unordered_set<const Function*>& conformanceFns, std::vector<Diagnostic>& out);

} // namespace Agni
