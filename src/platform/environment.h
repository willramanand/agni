#ifndef AGNI_SRC_PLATFORM_ENVIRONMENT_H_
#define AGNI_SRC_PLATFORM_ENVIRONMENT_H_

#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Value of an environment variable, or nullopt when unset; throws if it cannot
// be inspected.
std::optional<std::string> EnvironmentValue(const char* name);
// Prepare the OS representation while allocation is safe. A key by itself
// removes the variable. Apply can be called while unwinding a failed request.
class ProcessVariable {
 public:
  explicit ProcessVariable(const std::string& key);
  ProcessVariable(const std::string& key, const std::string& value);
  bool Apply() const noexcept;

 private:
#ifdef _WIN32
  std::wstring key_;
  std::wstring value_;
#else
  std::string key_;
  std::optional<std::string> value_;
#endif
};

// Read a canonical Agni setting.
std::optional<std::string> AgniEnv(const char* suffix);
bool StderrIsTerminal();
void SetStderrIsTerminalOverride(std::optional<bool> value);
std::filesystem::path ExecutablePath();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_ENVIRONMENT_H_
