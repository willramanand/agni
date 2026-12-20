#include "platform/CacheLocation.hpp"

#include <cstdio>
#include <filesystem>
#include <string>

#include "platform/Environment.hpp"

namespace
{
namespace Fs = std::filesystem;

auto Require(bool condition, const char* message) -> bool
{
    if (!condition)
    {
        std::fprintf(stderr, "%s\n", message);
        return false;
    }
    return true;
}

auto Set(const char* name, const std::string& value) -> bool
{
    return Require(Agni::ProcessVariable(name, value).Apply(), "set test path");
}

auto Unset(const char* name) -> bool
{
    return Require(Agni::ProcessVariable(name).Apply(), "unset test path");
}

auto CheckPath(const Fs::path& base, const Fs::path& relative) -> bool
{
    const auto k_Location = Agni::TryLocateCacheKey();
    if (!Require(k_Location.has_value(), "expected valid cache key location") ||
        !Require(k_Location->m_Base == base, "wrong trusted root") ||
        !Require(k_Location->m_Relative == relative, "wrong checked path"))
    {
        return false;
    }
    const auto k_Secret = Agni::TryCacheSecretPath();
    return Require(k_Secret.has_value() && *k_Secret == base / relative, "wrong cache key path");
}

auto CheckRejected(const char* expected) -> bool
{
    const auto k_Location = Agni::TryLocateCacheKey();
    return Require(!k_Location.has_value(), "accepted invalid location") &&
           Require(k_Location.error() == expected, "wrong path diagnostic");
}
} // namespace

auto main() -> int
{
#ifdef _WIN32
    const Fs::path k_Root = "C:/agni path";
    if (!Set("LOCALAPPDATA", "relative"))
    {
        return 1;
    }
#else
    const Fs::path k_Root = "/agni path";
    if (!Set("HOME", "relative") || !Set("XDG_CACHE_HOME", "relative"))
    {
        return 1;
    }
#endif
    constexpr char k_Override[] = "AGNI_INTERNAL_CACHE_SECRET_FILE";
    if (!Set(k_Override, (k_Root / "custom" / "key").string()) || !CheckPath(k_Root, Fs::path("custom") / "key") ||
        !Set(k_Override, "relative/file") ||
        !CheckRejected("AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path") || !Unset(k_Override))
    {
        return 1;
    }
#ifdef _WIN32
    if (!CheckRejected("cannot locate the cache key: LOCALAPPDATA is not an absolute path") ||
        !Set("LOCALAPPDATA", k_Root.string()))
    {
        return 1;
    }
#else
    if (!CheckRejected("cannot locate the cache key: HOME is not an absolute path") || !Set("HOME", k_Root.string()) ||
        !CheckPath(k_Root / ".cache", Fs::path("agni") / "cache-key") || !Set("XDG_CACHE_HOME", k_Root.string()))
    {
        return 1;
    }
#endif
    return CheckPath(k_Root, Fs::path("agni") / "cache-key") ? 0 : 1;
}
