#ifndef AGNI_SRC_DIAGNOSTICS_SCAN_REPORT_H_
#define AGNI_SRC_DIAGNOSTICS_SCAN_REPORT_H_

#include <iosfwd>

namespace Agni {

// AGNI_INTERNAL_TYPE_SCAN=1 enables the compiler's parser work report.
std::ostream* DefaultScanReport();

}  // namespace Agni

#endif  // AGNI_SRC_DIAGNOSTICS_SCAN_REPORT_H_
