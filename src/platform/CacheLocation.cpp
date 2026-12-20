#include "platform/CacheLocation.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#ifdef _WIN32
#include <cstdlib>
#include <cstring>
#include <memory>
#else
#include "platform/Environment.hpp"
#endif

namespace Agni
{
namespace Fs = std::filesystem;
namespace
{
// An environment variable as a path; empty or unset -> nullopt. Windows reads
// the UTF-16 value, so profile paths outside the ANSI code page survive.
std::expected<std::optional<Fs::path>, std::string> ReadEnvironmentPath(const char* name)
{
#ifdef _WIN32
    const std::wstring k_Wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    const auto k_Status = _wdupenv_s(&value, &size, k_Wide.c_str());
    std::unique_ptr<wchar_t, decltype(&std::free)> storage(value, &std::free);
    if (k_Status)
    {
        return std::unexpected(std::string("cannot read environment variable ") + name);
    }
    return value && *value ? std::optional<Fs::path>(Fs::path(value)) : std::nullopt;
#else
    const auto value = TryEnvironmentValue(name);
    if (!value)
    {
        return std::unexpected(value.error());
    }
    return *value && !(*value)->empty() ? std::optional<Fs::path>(Fs::path(**value)) : std::nullopt;
#endif
}
} // namespace

auto TryLocateCacheKey() -> std::expected<CacheKeyLocation, std::string>
{
    const auto k_File = ReadEnvironmentPath("AGNI_INTERNAL_CACHE_SECRET_FILE");
    if (!k_File)
    {
        return std::unexpected(k_File.error());
    }
    if (*k_File)
    {
        const Fs::path& path = **k_File;
        if (!path.is_absolute() || !path.has_filename())
        {
            return std::unexpected("AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
        }
        const auto k_Parent = path.parent_path();
        return CacheKeyLocation{k_Parent.parent_path(), k_Parent.filename() / path.filename()};
    }
#ifdef _WIN32
    const auto k_Local = ReadEnvironmentPath("LOCALAPPDATA");
    if (!k_Local)
    {
        return std::unexpected(k_Local.error());
    }
    if (!*k_Local || !(*k_Local)->is_absolute())
    {
        return std::unexpected("cannot locate the cache key: LOCALAPPDATA is not an absolute path");
    }
    return CacheKeyLocation{**k_Local, Fs::path("agni") / "cache-key"};
#else
    // XDG Base Directory: a relative XDG_CACHE_HOME is invalid and ignored.
    const auto xdg = ReadEnvironmentPath("XDG_CACHE_HOME");
    if (!xdg)
    {
        return std::unexpected(xdg.error());
    }
    if (*xdg && (*xdg)->is_absolute())
    {
        return CacheKeyLocation{**xdg, Fs::path("agni") / "cache-key"};
    }
    const auto home = ReadEnvironmentPath("HOME");
    if (!home)
    {
        return std::unexpected(home.error());
    }
    if (!*home || !(*home)->is_absolute())
    {
        return std::unexpected("cannot locate the cache key: HOME is not an absolute path");
    }
    return CacheKeyLocation{**home / ".cache", Fs::path("agni") / "cache-key"};
#endif
}

std::expected<Fs::path, std::string> TryCacheSecretPath()
{
    auto location = TryLocateCacheKey();
    if (!location)
    {
        return std::unexpected(location.error());
    }
    return location->m_Base / location->m_Relative;
}

} // namespace Agni
