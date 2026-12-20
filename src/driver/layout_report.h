#ifndef AGNI_SRC_DRIVER_LAYOUT_REPORT_H_
#define AGNI_SRC_DRIVER_LAYOUT_REPORT_H_

#include <string>

namespace crux {

struct Program;

// H3.1b3 (D703, layout oracle D-C54): `--emit-layout` JSON of the layout
// engine's result for every laid-out non-generic struct / c struct / c union of
// the non-std modules, sorted by name: {"records":[{name, kind, size, align,
// fields:[{name, offset, size, align}]}]}.
std::string LayoutReport(const Program& program);

}  // namespace crux

#endif  // AGNI_SRC_DRIVER_LAYOUT_REPORT_H_
