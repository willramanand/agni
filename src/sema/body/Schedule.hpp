#pragma once

#include <cstddef>
#include <vector>

#include "diagnostics/Diagnostic.hpp"

namespace Agni
{

struct Program;
struct Source;

// Summaries read imported interfaces. Finish a dependency level before
// entering its consumers, preserving loader order within each level.
auto PlanBodyBatches(const Program& program, const std::vector<size_t>& order) -> std::vector<std::vector<size_t>>;

// A unit's prefix can stop after earlier units have started work. Retain
// only its new diagnostics for ordered commit, including the stop case.
class UnitPrefixCapture
{
public:
    bool m_Stopped = false;
    bool m_Entered = false;

    void Detach(Source& source, size_t diagStart, size_t warnStart);
    void Restore(Source& source);

private:
    std::vector<Diagnostic> m_Diagnostics;
    std::vector<Diagnostic> m_Warnings;
};

} // namespace Agni
