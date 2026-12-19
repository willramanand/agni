#include "driver/file_export.h"

#include "source/source_file.h"

namespace crux {
bool FileExport::Validate(Source& source, bool standalone_check) const {
  if (selector.empty() && output.empty()) return false;
  if (!standalone_check || selector.empty() || output.empty()) {
    source.fail("E0005", exporter.usage, {0, 0});
  }
  return true;
}
}  // namespace crux
