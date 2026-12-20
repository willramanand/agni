#include "diagnostics/scan_report.h"

#include <iostream>
#include <optional>
#include <ostream>

#include "platform/environment.h"

namespace crux {

std::ostream* DefaultScanReport() {
  static const bool kReport = [] {
    const auto env = TryEnvironmentValue("AGNI_INTERNAL_TYPE_SCAN");
    return env && *env == "1";
  }();
  return kReport ? &std::cerr : nullptr;
}

}  // namespace crux
