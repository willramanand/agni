#ifndef AGNI_SRC_PLATFORM_ENVIRONMENT_H_
#define AGNI_SRC_PLATFORM_ENVIRONMENT_H_

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace crux {

// Value of an environment variable, or nullopt when unset.
[[nodiscard]] std::expected<std::optional<std::string>, std::string>
TryEnvironmentValue(const char* name);
// Wave R6: remove once callers use Try*
std::optional<std::string> EnvironmentValue(const char* name);
// Prepare the OS representation while allocation is safe. A key by itself
// removes the variable. Apply can be called while unwinding a failed request.
class ProcessVariable {
 public:
  explicit ProcessVariable(const std::string& key);
  ProcessVariable(const std::string& key, const std::string& value);
  [[nodiscard]] static std::expected<ProcessVariable, std::string> TryCreate(
      const std::string& key);
  [[nodiscard]] static std::expected<ProcessVariable, std::string> TryCreate(
      const std::string& key, const std::string& value);
  bool Apply() const noexcept;

 private:
  ProcessVariable() = default;
#ifdef _WIN32
  bool valid_ = true;
  std::wstring key_;
  std::wstring value_;
#else
  std::string key_;
  std::optional<std::string> value_;
#endif
};

// Read a canonical Agni setting.
[[nodiscard]] std::expected<std::optional<std::string>, std::string>
TryAgniEnv(const char* suffix);
// Wave R6: remove once callers use Try*
std::optional<std::string> AgniEnv(const char* suffix);
bool StderrIsTerminal();
void SetStderrIsTerminalOverride(std::optional<bool> value);
[[nodiscard]] std::expected<std::filesystem::path, std::string>
TryExecutablePath();
// Wave R6: remove once callers use Try*
std::filesystem::path ExecutablePath();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_ENVIRONMENT_H_
