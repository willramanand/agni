#ifndef AGNI_SRC_SOURCE_MODULE_LOOKUP_H_
#define AGNI_SRC_SOURCE_MODULE_LOOKUP_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/file_metadata.h"
#include "source/span.h"

namespace Agni {

// A lookup can return fresh bytes even on a miss. Treat the shared payload
// as opaque and immutable, and decode into a new module for each request.
struct ModuleAstLookup {
  bool source_hit = false;
  bool ast_hit = false;
  std::optional<FileStatMeta> stat;
  std::string source_text;
  std::vector<uint32_t> line_starts;
  std::vector<Span> skip_spans;
  std::shared_ptr<const std::string> ast_bytes;
};

}  // namespace Agni

#endif  // AGNI_SRC_SOURCE_MODULE_LOOKUP_H_
