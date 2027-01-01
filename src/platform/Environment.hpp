#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace Agni
{

// Value of an environment variable, or nullopt when unset.
[[nodiscard]]
auto TryEnvironmentValue(const char* name) -> std::expected<std::optional<std::string>, std::string>;
// Prepare the OS representation while allocation is safe. A key by itself
// removes the variable. Apply can be called while unwinding a failed request.
class ProcessVariable
{
public:
    explicit ProcessVariable(const std::string& key);
    ProcessVariable(const std::string& key, const std::string& value);
    [[nodiscard]]
    static auto TryCreate(const std::string& key) -> std::expected<ProcessVariable, std::string>;
    [[nodiscard]]
    static auto TryCreate(const std::string& key, const std::string& value)
        -> std::expected<ProcessVariable, std::string>;
    [[nodiscard]]
    auto Apply() const noexcept -> bool;

private:
    ProcessVariable() = default;
#ifdef _WIN32
    bool m_Valid = true;
    std::wstring m_Key;
    std::optional<std::wstring> m_Value;
#else
    std::string m_Key;
    std::optional<std::string> m_Value;
#endif
};

// Read a canonical Agni setting.
[[nodiscard]]
auto TryAgniEnv(const char* suffix) -> std::expected<std::optional<std::string>, std::string>;
auto StderrIsTerminal() -> bool;
void SetStderrIsTerminalOverride(std::optional<bool> value);
[[nodiscard]]
auto TryExecutablePath() -> std::expected<std::filesystem::path, std::string>;

} // namespace Agni
