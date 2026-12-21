#include "cli/ProjectRequest.hpp"

#include <cstddef>
#include <string_view>

namespace Agni::cli {
std::string_view ProjectRequest::Command() const {
  return arguments.size() > 1 ? arguments[1] : "help";
}

bool ProjectRequest::WantsJson() const {
  // Select a diagnostic format even if option parsing fails immediately.
  const bool run = Command() == "run";
  for (std::size_t i = 2; i < arguments.size(); ++i) {
    const std::string_view arg = arguments[i];
    if (run && arg == "--") {
      break;
    }
    if (arg == "--json" || (arg == "--format" && i + 1 < arguments.size() &&
                            std::string_view(arguments[i + 1]) == "json")) {
      return true;
    }
  }
  return false;
}
}  // namespace Agni::cli
