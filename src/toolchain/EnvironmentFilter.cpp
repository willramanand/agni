#include "toolchain/EnvironmentFilter.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Toolchain
{
namespace
{

[[nodiscard]]
auto ToUpperAscii(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_Ch : text)
    {
        if (k_Ch >= 'a' && k_Ch <= 'z')
        {
            out.push_back(static_cast<char>(k_Ch - 'a' + 'A'));
        }
        else
        {
            out.push_back(k_Ch);
        }
    }
    return out;
}

[[nodiscard]]
auto EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) noexcept -> bool
{
    if (a.size() != b.size())
    {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i)
    {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'a' && ca <= 'z')
        {
            ca = static_cast<unsigned char>(ca - 'a' + 'A');
        }
        if (cb >= 'a' && cb <= 'z')
        {
            cb = static_cast<unsigned char>(cb - 'a' + 'A');
        }
        if (ca != cb)
        {
            return false;
        }
    }
    return true;
}

[[nodiscard]]
auto StartsWithIgnoreCaseAscii(std::string_view text, std::string_view prefix) noexcept -> bool
{
    return text.size() >= prefix.size() && EqualsIgnoreCaseAscii(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]]
auto ContainsIgnoreCase(const std::vector<std::string>& list, std::string_view key) noexcept -> bool
{
    return std::any_of(list.begin(), list.end(),
                       [key](const std::string& item)
                       {
                           return EqualsIgnoreCaseAscii(item, key);
                       });
}

[[nodiscard]]
auto FindEnvIgnoreCase(const EnvMap& env, std::string_view key) -> std::optional<std::string>
{
    for (const auto& [k_Name, k_Val] : env)
    {
        if (EqualsIgnoreCaseAscii(k_Name, key))
        {
            return k_Val;
        }
    }
    return std::nullopt;
}

[[nodiscard]]
auto PathSeparator() noexcept -> char
{
#ifdef _WIN32
    return ';';
#else
    return ':';
#endif
}

[[nodiscard]]
auto BuildSafePath(const EnvMap& ambientEnv, ToolchainMode mode,
                   const std::vector<std::filesystem::path>& scopedPathPrefix, bool preserveAmbientPath) -> std::string
{
    const char k_Sep = PathSeparator();
    std::string out;
    const auto k_Append = [&out, k_Sep](std::string_view entry)
    {
        if (entry.empty())
        {
            return;
        }
        if (!out.empty())
        {
            out.push_back(k_Sep);
        }
        out.append(entry);
    };

    for (const auto& k_Prefix : scopedPathPrefix)
    {
        k_Append(Utf8PathToString(k_Prefix));
    }

    if (mode == ToolchainMode::Bundled)
    {
        if (preserveAmbientPath)
        {
            if (const auto k_AmbientPath = FindEnvIgnoreCase(ambientEnv, "PATH"))
            {
                k_Append(*k_AmbientPath);
            }
            return out;
        }
        if (!scopedPathPrefix.empty())
        {
#ifdef _WIN32
            if (const auto k_SysRoot = FindEnvIgnoreCase(ambientEnv, "SystemRoot"); k_SysRoot && !k_SysRoot->empty())
            {
                k_Append(*k_SysRoot + "\\System32");
                k_Append(*k_SysRoot);
            }
            else if (const auto k_WinDir = FindEnvIgnoreCase(ambientEnv, "WINDIR"); k_WinDir && !k_WinDir->empty())
            {
                k_Append(*k_WinDir + "\\System32");
                k_Append(*k_WinDir);
            }
#else
            k_Append("/usr/bin");
            k_Append("/bin");
#endif
            return out;
        }
        // Without an explicit prefix, keep minimal OS system dirs when SystemRoot is present.
#ifdef _WIN32
        if (const auto k_SysRoot = FindEnvIgnoreCase(ambientEnv, "SystemRoot"); k_SysRoot && !k_SysRoot->empty())
        {
            k_Append(*k_SysRoot + "\\System32");
            k_Append(*k_SysRoot);
            return out;
        }
#else
        if (const auto k_AmbientPath = FindEnvIgnoreCase(ambientEnv, "PATH"); k_AmbientPath && !k_AmbientPath->empty())
        {
            k_Append("/usr/bin");
            k_Append("/bin");
            return out;
        }
#endif
        return out;
    }

    if (const auto k_AmbientPath = FindEnvIgnoreCase(ambientEnv, "PATH"))
    {
        k_Append(*k_AmbientPath);
    }
    return out;
}

void UpsertSetEntry(std::vector<std::pair<std::string, std::string>>& entries, std::string key, std::string value)
{
    for (auto& [k_Existing, k_Val] : entries)
    {
        if (EqualsIgnoreCaseAscii(k_Existing, key))
        {
            k_Existing = std::move(key);
            k_Val = std::move(value);
            return;
        }
    }
    entries.emplace_back(std::move(key), std::move(value));
}

void RemoveFromUnset(std::vector<std::string>& unsetKeys, std::string_view key)
{
    std::erase_if(unsetKeys,
                  [key](const std::string& item)
                  {
                      return EqualsIgnoreCaseAscii(item, key);
                  });
}

} // namespace

auto IsImplicitCompilerEnvVar(std::string_view key) noexcept -> bool
{
    static constexpr std::array<std::string_view, 19> k_Vars = {
        "LIB",
        "LIBPATH",
        "INCLUDE",
        "CPATH",
        "C_INCLUDE_PATH",
        "CPLUS_INCLUDE_PATH",
        "OBJC_INCLUDE_PATH",
        "OBJCPLUS_INCLUDE_PATH",
        "LIBRARY_PATH",
        "LD_LIBRARY_PATH",
        "LD_PRELOAD",
        "DYLD_LIBRARY_PATH",
        "DYLD_FALLBACK_LIBRARY_PATH",
        "COMPILER_PATH",
        "GCC_EXEC_PREFIX",
        "LINK",
        "_LINK_",
        "CL",
        "_CL_",
    };
    const std::string k_Upper = ToUpperAscii(key);
    if (k_Upper.starts_with("PKG_CONFIG_"))
    {
        return true;
    }
    return std::find(k_Vars.begin(), k_Vars.end(), k_Upper) != k_Vars.end();
}

auto IsOsEssentialEnvVar(std::string_view key) noexcept -> bool
{
    static constexpr std::array<std::string_view, 17> k_Vars = {
        "SYSTEMROOT",   "WINDIR",       "COMSPEC",     "SYSTEMDRIVE", "TEMP",    "TMP",
        "TMPDIR",       "HOME",         "USERPROFILE", "HOMEDRIVE",   "HOMEPATH", "LOCALAPPDATA",
        "APPDATA",      "LANG",         "TZ",          "TERM",        "PATH",
    };
    if (StartsWithIgnoreCaseAscii(key, "LC_"))
    {
        return true;
    }
    const std::string k_Upper = ToUpperAscii(key);
    return std::find(k_Vars.begin(), k_Vars.end(), k_Upper) != k_Vars.end();
}

auto BuildScopedSubprocessEnv(const EnvMap& ambientEnv, ToolchainMode mode,
                              const std::vector<std::string>& preserveExplicit,
                              const std::vector<std::filesystem::path>& scopedPathPrefix,
                              const std::vector<std::pair<std::string, std::string>>& explicitOverrides)
    -> ScopedSubprocessEnv
{
    ScopedSubprocessEnv result;
    const bool k_PreserveAmbientPath = ContainsIgnoreCase(preserveExplicit, "PATH");

    for (const auto& [k_Key, k_Val] : ambientEnv)
    {
        if (EqualsIgnoreCaseAscii(k_Key, "PATH"))
        {
            continue; // Handled uniformly below.
        }
        const bool k_ExplicitKeep = ContainsIgnoreCase(preserveExplicit, k_Key);
        if (mode == ToolchainMode::Bundled && IsImplicitCompilerEnvVar(k_Key) && !k_ExplicitKeep)
        {
            result.m_UnsetKeys.push_back(k_Key);
            continue;
        }
        if (mode == ToolchainMode::Bundled && !IsOsEssentialEnvVar(k_Key) && !k_ExplicitKeep)
        {
            result.m_UnsetKeys.push_back(k_Key);
            continue;
        }
        result.m_EffectiveEnv.insert_or_assign(k_Key, k_Val);
    }

    const bool k_HasAmbientPath = FindEnvIgnoreCase(ambientEnv, "PATH").has_value();
    if (k_HasAmbientPath || !scopedPathPrefix.empty())
    {
        std::string scopedPath = BuildSafePath(ambientEnv, mode, scopedPathPrefix, k_PreserveAmbientPath);
        if (!scopedPath.empty())
        {
            result.m_EffectiveEnv.insert_or_assign("PATH", scopedPath);
            UpsertSetEntry(result.m_SetEntries, "PATH", std::move(scopedPath));
        }
        else if (k_HasAmbientPath)
        {
            result.m_UnsetKeys.emplace_back("PATH");
        }
    }

    for (const auto& [k_Key, k_Val] : explicitOverrides)
    {
        RemoveFromUnset(result.m_UnsetKeys, k_Key);
        result.m_EffectiveEnv.insert_or_assign(k_Key, k_Val);
        UpsertSetEntry(result.m_SetEntries, k_Key, k_Val);
    }

    return result;
}

} // namespace Agni::Toolchain
