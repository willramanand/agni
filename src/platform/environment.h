#ifndef AGNI_SRC_PLATFORM_ENVIRONMENT_H_
#define AGNI_SRC_PLATFORM_ENVIRONMENT_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Value of an environment variable, or nullopt when unset; throws if it cannot
// be inspected.
std::optional<std::string> EnvironmentValue(const char* name);
// Read a canonical Agni setting.
std::optional<std::string> AgniEnv(const char* suffix);
bool StderrIsTerminal();
void SetStderrIsTerminalOverride(std::optional<bool> value);
std::filesystem::path ExecutablePath();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_ENVIRONMENT_H_
