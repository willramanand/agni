#pragma once

#include <string_view>

namespace Agni::Project {
struct MenuResult {
  const char* command;  // static argument for the normal driver, null to exit
                        // with status
  int status;
};

// Call on the main thread before starting workers. Returns --help without
// painting if interactive input or output is unavailable. Always restores
// terminal state first.
MenuResult TerminalMenu(std::string_view color_flag = {});
}  // namespace Agni::Project
