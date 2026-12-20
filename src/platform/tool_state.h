#ifndef AGNI_SRC_PLATFORM_TOOL_STATE_H_
#define AGNI_SRC_PLATFORM_TOOL_STATE_H_

#include <filesystem>

namespace crux {
// Query the process without loading the requested library.
bool IsLibraryMapped(const std::filesystem::path& library);
}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_TOOL_STATE_H_
