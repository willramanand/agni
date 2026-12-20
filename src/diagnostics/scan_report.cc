#include "diagnostics/scan_report.h"

#include <iostream>
#include <optional>
#include <ostream>

#include "platform/environment.h"

namespace crux {

std::ostream* DefaultScanReport() {
  static const bool kReport =
      EnvironmentValue("AGNI_INTERNAL_TYPE_SCAN").value_or("") == "1";
  return kReport ? &std::cerr : nullptr;
}

}  // namespace crux
