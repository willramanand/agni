#include "platform/CacheLocation.hpp"

#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "platform/Environment.hpp"

namespace
{
namespace Fs = std::filesystem;

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        throw std::runtime_error(message);
    }
}

void Set(const char* name, const std::string& value)
{
    Require(Agni::ProcessVariable(name, value).Apply(), "set test path");
}

void Unset(const char* name)
{
    Require(Agni::ProcessVariable(name).Apply(), "unset test path");
}

void CheckPath(const Fs::path& base, const Fs::path& relative)
{
    const auto k_Location = Agni::TryLocateCacheKey();
    Require(k_Location.has_value(), "expected valid cache key location");
    Require(k_Location->m_Base == base, "wrong trusted root");
    Require(k_Location->m_Relative == relative, "wrong checked path");
    const auto k_Secret = Agni::TryCacheSecretPath();
    Require(k_Secret.has_value() && *k_Secret == base / relative, "wrong cache key path");
}

void CheckRejected(const char* expected)
{
    const auto k_Location = Agni::TryLocateCacheKey();
    Require(!k_Location.has_value(), "accepted invalid location");
    Require(k_Location.error() == expected, "wrong path diagnostic");
}
} // namespace

auto main() -> int
try
{
#ifdef _WIN32
    const Fs::path k_Root = "C:/agni path";
    Set("LOCALAPPDATA", "relative");
#else
    const Fs::path root = "/agni path";
    Set("HOME", "relative");
    Set("XDG_CACHE_HOME", "relative");
#endif
    constexpr char k_Override[] = "AGNI_INTERNAL_CACHE_SECRET_FILE";
    Set(k_Override, (k_Root / "custom" / "key").string());
    CheckPath(k_Root, Fs::path("custom") / "key");
    Set(k_Override, "relative/file");
    CheckRejected("AGNI_INTERNAL_CACHE_SECRET_FILE must be an absolute file path");
    Unset(k_Override);
#ifdef _WIN32
    CheckRejected("cannot locate the cache key: LOCALAPPDATA is not an absolute path");
    Set("LOCALAPPDATA", k_Root.string());
#else
    CheckRejected("cannot locate the cache key: HOME is not an absolute path");
    Set("HOME", root.string());
    CheckPath(root / ".cache", Fs::path("agni") / "cache-key");
    Set("XDG_CACHE_HOME", root.string());
#endif
    CheckPath(k_Root, Fs::path("agni") / "cache-key");
    return 0;
}
catch (const std::exception& error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
