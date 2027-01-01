#include "platform/Environment.hpp"

#include <atomic>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <stdlib.h>

#include <cstddef>
#include <string_view>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#else
#include <unistd.h>
#endif

namespace Agni
{

#ifdef _WIN32
namespace
{
auto ToWide(std::string_view text) -> std::expected<std::wstring, std::string>
{
    if (text.empty())
    {
        return std::wstring{};
    }
    const int k_Count = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (k_Count == 0)
    {
        return std::unexpected(std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
    }
    std::wstring result(static_cast<std::size_t>(k_Count), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), k_Count))
    {
        return std::unexpected(std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
    }
    return result;
}
auto FromWide(std::wstring_view text) -> std::expected<std::string, std::string>
{
    if (text.empty())
    {
        return std::string{};
    }
    const int k_Count =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (k_Count == 0)
    {
        return std::unexpected(std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
    }
    std::string result(static_cast<std::size_t>(k_Count), '\0');
    if (!WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), k_Count, nullptr,
                             nullptr))
    {
        return std::unexpected(std::error_code(static_cast<int>(GetLastError()), std::system_category()).message());
    }
    return result;
}
} // namespace

ProcessVariable::ProcessVariable(const std::string& key)
{
    if (auto wide = ToWide(key))
    {
        m_Key = std::move(*wide);
    }
    else
    {
        m_Valid = false;
    }
}
ProcessVariable::ProcessVariable(const std::string& key, const std::string& value)
{
    auto wideKey = ToWide(key);
    auto wideValue = ToWide(value);
    if (wideKey && wideValue)
    {
        m_Key = std::move(*wideKey);
        m_Value = std::move(*wideValue);
    }
    else
    {
        m_Valid = false;
    }
}
auto ProcessVariable::TryCreate(const std::string& key) -> std::expected<ProcessVariable, std::string>
{
    auto wide = ToWide(key);
    if (!wide)
    {
        return std::unexpected(wide.error());
    }
    ProcessVariable var;
    var.m_Key = std::move(*wide);
    return var;
}
auto ProcessVariable::TryCreate(const std::string& key, const std::string& value)
    -> std::expected<ProcessVariable, std::string>
{
    auto wideKey = ToWide(key);
    if (!wideKey)
    {
        return std::unexpected(wideKey.error());
    }
    auto wideValue = ToWide(value);
    if (!wideValue)
    {
        return std::unexpected(wideValue.error());
    }
    ProcessVariable var;
    var.m_Key = std::move(*wideKey);
    var.m_Value = std::move(*wideValue);
    return var;
}
auto ProcessVariable::Apply() const noexcept -> bool
{
    if (!m_Valid || m_Key.empty() || m_Key.find(L'=') != std::wstring::npos)
    {
        return false;
    }
    if (!m_Value)
    {
        (void)_wputenv_s(m_Key.c_str(), L"");
        return SetEnvironmentVariableW(m_Key.c_str(), nullptr) != 0 || GetLastError() == ERROR_ENVVAR_NOT_FOUND;
    }
    if (m_Value->empty())
    {
        // Clear any stale non-empty CRT entry first, then record empty in the Win32
        // process environment (CRT _wputenv_s deletes empty values).
        (void)_wputenv_s(m_Key.c_str(), L"");
        return SetEnvironmentVariableW(m_Key.c_str(), L"") != 0;
    }
    const bool k_WinOk = SetEnvironmentVariableW(m_Key.c_str(), m_Value->c_str()) != 0;
    if (k_WinOk)
    {
        (void)_wputenv_s(m_Key.c_str(), m_Value->c_str());
    }
    return k_WinOk;
}
#else
ProcessVariable::ProcessVariable(const std::string& key) : m_Key(key)
{
}
ProcessVariable::ProcessVariable(const std::string& key, const std::string& value) : m_Key(key), m_Value(value)
{
}
auto ProcessVariable::TryCreate(const std::string& key) -> std::expected<ProcessVariable, std::string>
{
    return ProcessVariable(key);
}
auto ProcessVariable::TryCreate(const std::string& key, const std::string& value)
    -> std::expected<ProcessVariable, std::string>
{
    return ProcessVariable(key, value);
}
auto ProcessVariable::Apply() const noexcept -> bool
{
    return m_Value ? ::setenv(m_Key.c_str(), m_Value->c_str(), 1) == 0 : ::unsetenv(m_Key.c_str()) == 0;
}
#endif

auto TryEnvironmentValue(const char* name) -> std::expected<std::optional<std::string>, std::string>
{
#ifdef _WIN32
    if (!name || !*name)
    {
        return std::optional<std::string>{};
    }
    auto wideName = ToWide(name);
    if (!wideName)
    {
        return std::unexpected(wideName.error());
    }
    std::wstring buffer(256, L'\0');
    for (;;)
    {
        SetLastError(ERROR_SUCCESS);
        const DWORD k_Written =
            GetEnvironmentVariableW(wideName->c_str(), buffer.data(), static_cast<DWORD>(buffer.size()));
        if (k_Written == 0)
        {
            const DWORD k_Error = GetLastError();
            if (k_Error == ERROR_ENVVAR_NOT_FOUND)
            {
                return std::optional<std::string>{};
            }
            if (k_Error == ERROR_SUCCESS)
            {
                return std::optional<std::string>{std::string{}};
            }
            return std::unexpected(std::error_code(static_cast<int>(k_Error), std::system_category()).message());
        }
        if (k_Written < buffer.size())
        {
            buffer.resize(k_Written);
            auto utf8 = FromWide(buffer);
            if (!utf8)
            {
                return std::unexpected(utf8.error());
            }
            return std::optional<std::string>{std::move(*utf8)};
        }
        buffer.resize(k_Written);
    }
#else
    const char* const k_Value = std::getenv(name);
    return k_Value ? std::optional<std::string>{k_Value} : std::nullopt;
#endif
}
auto TryAgniEnv(const char* suffix) -> std::expected<std::optional<std::string>, std::string>
{
    if (!suffix || !*suffix)
    {
        return std::optional<std::string>{};
    }
    const std::string k_Primary = std::string("AGNI_") + suffix;
    return TryEnvironmentValue(k_Primary.c_str());
}

namespace
{
auto StderrTtyOverride() -> std::atomic<int>&
{
    static std::atomic<int> state{-1}; // -1 = unset, 0 = false, 1 = true
    return state;
}
} // namespace

void SetStderrIsTerminalOverride(std::optional<bool> value)
{
    StderrTtyOverride().store(value ? (*value ? 1 : 0) : -1, std::memory_order_release);
}

auto StderrIsTerminal() -> bool
{
    const int k_Forced = StderrTtyOverride().load(std::memory_order_acquire);
    if (k_Forced >= 0)
    {
        return k_Forced != 0;
    }
#ifdef _WIN32
    const HANDLE k_Handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD mode = 0;
    return k_Handle && k_Handle != INVALID_HANDLE_VALUE && GetConsoleMode(k_Handle, &mode) != 0;
#else
    return ::isatty(2) != 0;
#endif
}

auto TryExecutablePath() -> std::expected<std::filesystem::path, std::string>
{
#ifdef _WIN32
    char* path = nullptr;
    if (_get_pgmptr(&path) || !path)
    {
        return std::unexpected("cannot locate compiler executable");
    }
    // Resolve symlinks so Agni locates its installed assets relative to the real
    // executable, as /proc/self/exe does on Linux.
    std::error_code error;
    auto resolved = std::filesystem::canonical(path, error);
    if (!error)
    {
        return resolved;
    }
    std::error_code absError;
    auto absolute = std::filesystem::absolute(path, absError);
    if (absError)
    {
        return std::unexpected("cannot locate compiler executable: " + absError.message());
    }
    return absolute;
#else
    std::error_code error;
    auto resolved = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error)
    {
        return std::unexpected("cannot locate compiler executable: " + error.message());
    }
    return resolved;
#endif
}

} // namespace Agni
