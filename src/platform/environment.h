#ifndef AGNI_SRC_PLATFORM_ENVIRONMENT_H_
#define AGNI_SRC_PLATFORM_ENVIRONMENT_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Value of an environment variable, or nullopt when unset; throws if it cannot
// be inspected.
std::optional<std::string> environment_value(const char* name);
// Read a canonical Agni setting.
std::optional<std::string> agni_env(const char* suffix);
bool stderr_is_terminal();
void set_stderr_is_terminal_override(std::optional<bool> value);
std::filesystem::path executable_path();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_ENVIRONMENT_H_
