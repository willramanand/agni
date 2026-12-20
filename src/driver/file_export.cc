#include "driver/file_export.h"

#include <expected>

namespace Agni {
std::expected<bool, const char*> FileExport::Validate(
    bool standalone_check) const {
  if (selector.empty() && output.empty()) return false;
  if (!standalone_check || selector.empty() || output.empty()) {
    return std::unexpected(exporter.usage);
  }
  return true;
}
}  // namespace Agni
