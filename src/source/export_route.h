#ifndef AGNI_SRC_SOURCE_EXPORT_ROUTE_H_
#define AGNI_SRC_SOURCE_EXPORT_ROUTE_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "base/digest.h"
#include "base/file_metadata.h"

namespace crux {

// A discovered re-export route can outlive a load, including a load without a
// snapshot. Preserve every bypassed source observation in walk order.
inline constexpr size_t kModuleExportHopLimit = 32;

struct ModuleExportHop {
  std::string module_name;
  std::string rel_path;  // forward-slash path relative to `std_root`
  Digest source_blake3{};
  FileStatMeta stat{};
  uint32_t source_size = 0;
  int64_t stored_at_ns = 0;
};

struct ModuleExportRoute {
  std::string from_module;
  std::string symbol_name;
  std::string target_module;
  std::string target_symbol;
  std::vector<ModuleExportHop> hops;
};

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_EXPORT_ROUTE_H_
