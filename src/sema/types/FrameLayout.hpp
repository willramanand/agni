#pragma once

#include <vector>

namespace crux
{
struct Program;
struct Structure;
struct Source;

// Measure the checked operation after the async transform installs its fields.
void MeasureAsyncFrame(Program& program, const Structure& operation, Source& source);

// Invalidate all by-value parents before remeasuring finalized instances.
// A parent cannot retain its child's provisional frame layout.
void RemeasureAsyncFrames(Program& program, const std::vector<const Structure*>& frames);
} // namespace crux
