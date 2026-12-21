#pragma once

#include <string>

namespace Agni
{

struct Program;

// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout
// engine's result for every laid-out non-generic struct / c struct / c union of
// the non-std modules, sorted by name: {"records":[{name, kind, size, align,
// fields:[{name, offset, size, align}]}]}.
auto LayoutReport(const Program& program) -> std::string;

} // namespace Agni
