#pragma once

#include <cstddef>
#include <vector>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni
{

struct Source;
struct Type;
struct Program;
struct MatchValuePattern;

// Keep source positions even when the sweep sorts by value. Guards still
// validate the written range, but contribute no coverage or overlap.
class MatchIntervals
{
public:
    void Add(Source& source, const MatchValuePattern& pattern, Wide low, Wide high, size_t armIndex, bool guarded);
    void Check(const Program& program, Source& source, const Type& type, bool wildcard, Span span);

private:
    struct Interval
    {
        Wide m_Low, m_High;
        Span m_Span;
        size_t m_Arm;
    };
    std::vector<Interval> m_Intervals;
};

} // namespace Agni
