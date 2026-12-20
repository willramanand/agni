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
auto ReadEnvironmentPath(const char* name) -> std::expected<std::optional<Fs::path>, std::string>
{
#ifdef _WIN32
    const std::wstring k_Wide(name, name + std::strlen(name));
    wchar_t* value = nullptr;
    size_t size = 0;
    const auto k_Status = _wdupenv_s(&value, &size, k_Wide.c_str());
    const std::unique_ptr<wchar_t, decltype(&std::free)> k_Storage(value, &std::free);
    if (k_Status)
    {
        return std::unexpected(std::string("cannot read environment variable ") + name);
    }
    return value && *value ? std::optional<Fs::path>(Fs::path(value)) : std::nullopt;
#else
    const auto k_Value = TryEnvironmentValue(name);
    if (!k_Value)
    {
        return std::unexpected(k_Value.error());
    }
    return *k_Value && !(*k_Value)->empty() ? std::optional<Fs::path>(Fs::path(**k_Value)) : std::nullopt;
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
    const auto k_Xdg = ReadEnvironmentPath("XDG_CACHE_HOME");
    if (!k_Xdg)
    {
        return std::unexpected(k_Xdg.error());
    }
    if (*k_Xdg && (*k_Xdg)->is_absolute())
    {
        return CacheKeyLocation{**k_Xdg, Fs::path("agni") / "cache-key"};
    }
    const auto k_Home = ReadEnvironmentPath("HOME");
    if (!k_Home)
    {
        return std::unexpected(k_Home.error());
    }
    if (!*k_Home || !(*k_Home)->is_absolute())
    {
        return std::unexpected("cannot locate the cache key: HOME is not an absolute path");
    }
    return CacheKeyLocation{**k_Home / ".cache", Fs::path("agni") / "cache-key"};
#endif
}

auto TryCacheSecretPath() -> std::expected<Fs::path, std::string>
{
    auto location = TryLocateCacheKey();
    if (!location)
    {
        return std::unexpected(location.error());
    }
    return location->m_Base / location->m_Relative;
}

} // namespace Agni
