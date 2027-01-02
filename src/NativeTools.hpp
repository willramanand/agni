#pragma once

#include "config.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/ToolState.hpp"

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::NativeTools
{
namespace Fs = std::filesystem;

#ifdef AGNI_PORTABLE_FLAVOR
inline constexpr bool k_PortableFlavor = (AGNI_PORTABLE_FLAVOR != 0);
#else
inline constexpr bool k_PortableFlavor = false;
#endif

// Shared with stdlib resolution. A copied executable never uses build-machine paths.
auto Development() -> bool;

#ifdef _WIN32
struct WindowsSdk
{
    std::vector<Fs::path> m_Libraries{};
    std::vector<Fs::path> m_Includes{};
};
auto InstalledWindowsSdk() -> const WindowsSdk&;
#endif

inline auto Regular(const Fs::path& path, bool preserveLeaf = false) -> Fs::path
{
    std::error_code ec;
    if (!path.is_absolute() || !Fs::is_regular_file(path, ec))
    {
        return {};
    }
    // Multicall binaries (ld.lld -> lld, llvm-ar, llvm-symbolizer) dispatch by argv[0].
    auto const k_Resolved = Fs::canonical(preserveLeaf ? path.parent_path() : path, ec);
    if (ec || !k_Resolved.is_absolute())
    {
        return {};
    }
    return preserveLeaf ? k_Resolved / path.filename() : k_Resolved;
}

inline auto IsPathInsideRoot(const Fs::path& candidate, const Fs::path& root) -> bool
{
    auto candIt = candidate.begin();
    auto rootIt = root.begin();
    for (; rootIt != root.end(); ++rootIt, ++candIt)
    {
        if (candIt == candidate.end() || *candIt != *rootIt)
        {
            return false;
        }
    }
    return true;
}

inline auto IsExplicitEnvSet(const char* key) -> bool
{
    const auto k_Val = TryEnvironmentValue(key);
    return k_Val && k_Val->has_value();
}

namespace Detail
{
inline auto SkipJsonWs(std::string_view text, size_t& pos) noexcept -> void
{
    while (pos < text.size())
    {
        const char k_C = text[pos];
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
        {
            ++pos;
        }
        else
        {
            break;
        }
    }
}

inline auto ParseJsonStringToken(std::string_view text, size_t& pos, std::string& out) -> bool
{
    if (pos >= text.size() || text[pos] != '"')
    {
        return false;
    }
    ++pos;
    out.clear();
    while (pos < text.size())
    {
        const char k_C = text[pos++];
        if (k_C == '"')
        {
            return true;
        }
        if (k_C == '\\')
        {
            if (pos >= text.size())
            {
                return false;
            }
            const char k_Esc = text[pos++];
            switch (k_Esc)
            {
            case '"':
            case '\\':
            case '/':
                out.push_back(k_Esc);
                break;
            case 'b':
                out.push_back('\b');
                break;
            case 'f':
                out.push_back('\f');
                break;
            case 'n':
                out.push_back('\n');
                break;
            case 'r':
                out.push_back('\r');
                break;
            case 't':
                out.push_back('\t');
                break;
            default:
                return false;
            }
        }
        else if (static_cast<unsigned char>(k_C) < 0x20U)
        {
            return false;
        }
        else
        {
            out.push_back(k_C);
        }
    }
    return false;
}

inline auto SkipJsonValue(std::string_view text, size_t& pos, int depth = 0) -> bool
{
    if (depth > 32)
    {
        return false;
    }
    SkipJsonWs(text, pos);
    if (pos >= text.size())
    {
        return false;
    }
    const char k_C = text[pos];
    if (k_C == '"')
    {
        std::string tmp;
        return ParseJsonStringToken(text, pos, tmp);
    }
    if (k_C == '{' || k_C == '[')
    {
        const char k_Close = (k_C == '{') ? '}' : ']';
        ++pos;
        SkipJsonWs(text, pos);
        if (pos < text.size() && text[pos] == k_Close)
        {
            ++pos;
            return true;
        }
        while (pos < text.size())
        {
            if (k_C == '{')
            {
                std::string key;
                if (!ParseJsonStringToken(text, pos, key))
                {
                    return false;
                }
                SkipJsonWs(text, pos);
                if (pos >= text.size() || text[pos] != ':')
                {
                    return false;
                }
                ++pos;
            }
            if (!SkipJsonValue(text, pos, depth + 1))
            {
                return false;
            }
            SkipJsonWs(text, pos);
            if (pos >= text.size())
            {
                return false;
            }
            if (text[pos] == k_Close)
            {
                ++pos;
                return true;
            }
            if (text[pos] != ',')
            {
                return false;
            }
            ++pos;
            SkipJsonWs(text, pos);
        }
        return false;
    }
    while (pos < text.size())
    {
        const char k_Ch = text[pos];
        if (k_Ch == ',' || k_Ch == '}' || k_Ch == ']' || k_Ch == ' ' || k_Ch == '\t' || k_Ch == '\r' || k_Ch == '\n')
        {
            return true;
        }
        ++pos;
    }
    return true;
}

inline auto ExtractObjectStringMap(std::string_view objectText,
                                   std::vector<std::pair<std::string, std::string>>& outPairs) -> bool
{
    size_t pos = 0;
    SkipJsonWs(objectText, pos);
    if (pos >= objectText.size() || objectText[pos] != '{')
    {
        return false;
    }
    ++pos;
    SkipJsonWs(objectText, pos);
    if (pos < objectText.size() && objectText[pos] == '}')
    {
        return true;
    }
    while (pos < objectText.size())
    {
        std::string key;
        if (!ParseJsonStringToken(objectText, pos, key))
        {
            return false;
        }
        SkipJsonWs(objectText, pos);
        if (pos >= objectText.size() || objectText[pos] != ':')
        {
            return false;
        }
        ++pos;
        SkipJsonWs(objectText, pos);
        if (pos < objectText.size() && objectText[pos] == '"')
        {
            std::string val;
            if (!ParseJsonStringToken(objectText, pos, val))
            {
                return false;
            }
            outPairs.emplace_back(std::move(key), std::move(val));
        }
        else if (!SkipJsonValue(objectText, pos, 1))
        {
            return false;
        }
        SkipJsonWs(objectText, pos);
        if (pos >= objectText.size())
        {
            return false;
        }
        if (objectText[pos] == '}')
        {
            return true;
        }
        if (objectText[pos] != ',')
        {
            return false;
        }
        ++pos;
        SkipJsonWs(objectText, pos);
    }
    return false;
}

inline auto ExtractTopLevelSection(std::string_view jsonText, std::string_view wantKey, std::string_view& outValue,
                                   bool& outIsObject) -> bool
{
    size_t pos = 0;
    SkipJsonWs(jsonText, pos);
    if (pos >= jsonText.size() || jsonText[pos] != '{')
    {
        return false;
    }
    ++pos;
    SkipJsonWs(jsonText, pos);
    if (pos < jsonText.size() && jsonText[pos] == '}')
    {
        return false;
    }
    while (pos < jsonText.size())
    {
        std::string key;
        if (!ParseJsonStringToken(jsonText, pos, key))
        {
            return false;
        }
        SkipJsonWs(jsonText, pos);
        if (pos >= jsonText.size() || jsonText[pos] != ':')
        {
            return false;
        }
        ++pos;
        SkipJsonWs(jsonText, pos);
        const size_t k_ValStart = pos;
        const bool k_IsObj = (pos < jsonText.size() && jsonText[pos] == '{');
        if (!SkipJsonValue(jsonText, pos, 0))
        {
            return false;
        }
        if (key == wantKey)
        {
            outValue = jsonText.substr(k_ValStart, pos - k_ValStart);
            outIsObject = k_IsObj;
            return true;
        }
        SkipJsonWs(jsonText, pos);
        if (pos >= jsonText.size())
        {
            return false;
        }
        if (jsonText[pos] == '}')
        {
            return false;
        }
        if (jsonText[pos] != ',')
        {
            return false;
        }
        ++pos;
        SkipJsonWs(jsonText, pos);
    }
    return false;
}

inline auto SafeRelativeToolPath(std::string_view rel) -> bool
{
    if (rel.empty() || rel.front() == '/' || rel.front() == '\\')
    {
        return false;
    }
    if (rel.size() >= 2 && rel[1] == ':')
    {
        return false;
    }
    if (rel.find('\\') != std::string_view::npos)
    {
        return false;
    }
    size_t start = 0;
    while (start <= rel.size())
    {
        const size_t k_Slash = rel.find('/', start);
        const std::string_view k_Seg =
            (k_Slash == std::string_view::npos) ? rel.substr(start) : rel.substr(start, k_Slash - start);
        if (k_Seg.empty() || k_Seg == "." || k_Seg == "..")
        {
            return false;
        }
        if (k_Slash == std::string_view::npos)
        {
            break;
        }
        start = k_Slash + 1;
    }
    return true;
}

struct CachedBundledState
{
    bool m_Populated = false;
    Fs::path m_ExePath;
    std::string m_ModeEnv;
    bool m_ManifestExists = false;
    uint64_t m_ManifestSize = 0;
    int64_t m_ManifestMtime = 0;
    std::string m_Mode; // "bundled", "development", "system", "invalid"
    bool m_ManifestValid = false;
    Fs::path m_Root;
    Fs::path m_ManifestPath;
    std::string m_ManifestId;
    std::string m_DefaultProfile;
    std::string m_ResourceDirRel;
    std::vector<std::pair<std::string, std::string>> m_ToolRels;
};

inline auto LoadBundledState() -> CachedBundledState
{
    static std::mutex mu;
    static CachedBundledState cache;

    const auto k_ExeRes = TryExecutablePath();
    Fs::path canonExe;
    std::error_code ec;
    if (k_ExeRes)
    {
        canonExe = Fs::canonical(*k_ExeRes, ec);
        if (ec)
        {
            canonExe = *k_ExeRes;
            ec.clear();
        }
    }
    const auto k_ModeRes = TryEnvironmentValue("AGNI_TOOLCHAIN_MODE");
    const std::string k_ModeEnv = (k_ModeRes && *k_ModeRes) ? **k_ModeRes : std::string("\x01unset");

    Fs::path root;
    Fs::path manifestPath;
    bool manifestExists = false;
    uint64_t manifestSize = 0;
    int64_t manifestMtime = 0;
    if (!canonExe.empty())
    {
        const Fs::path k_Parent = canonExe.parent_path();
        root = (k_Parent.filename() == "bin") ? k_Parent.parent_path() : k_Parent;
        if (!root.empty())
        {
            manifestPath = root / "toolchain.json";
            manifestExists = Fs::is_regular_file(manifestPath, ec) && !ec;
            if (manifestExists)
            {
                manifestSize = static_cast<uint64_t>(Fs::file_size(manifestPath, ec));
                if (ec)
                {
                    manifestSize = 0;
                    ec.clear();
                }
                const auto k_Stamp = Fs::last_write_time(manifestPath, ec);
                if (!ec)
                {
                    manifestMtime = static_cast<int64_t>(k_Stamp.time_since_epoch().count());
                }
                ec.clear();
            }
        }
    }

    const std::lock_guard<std::mutex> k_Lock(mu);
    if (cache.m_Populated && cache.m_ExePath == canonExe && cache.m_ModeEnv == k_ModeEnv &&
        cache.m_ManifestExists == manifestExists && cache.m_ManifestSize == manifestSize &&
        cache.m_ManifestMtime == manifestMtime)
    {
        return cache;
    }

    CachedBundledState next;
    next.m_Populated = true;
    next.m_ExePath = canonExe;
    next.m_ModeEnv = k_ModeEnv;
    next.m_ManifestExists = manifestExists;
    next.m_ManifestSize = manifestSize;
    next.m_ManifestMtime = manifestMtime;
    next.m_Root = root;
    next.m_ManifestPath = manifestPath;

    if (k_ModeEnv != "\x01unset")
    {
        if (k_ModeEnv == "bundled" || k_ModeEnv == "system" || k_ModeEnv == "development")
        {
            next.m_Mode = k_ModeEnv;
        }
        else
        {
            next.m_Mode = "invalid";
        }
    }
    else if (Development())
    {
        next.m_Mode = manifestExists ? "bundled" : "development";
    }
    else if (k_PortableFlavor || manifestExists)
    {
        next.m_Mode = "bundled";
    }
    else
    {
        next.m_Mode = "system";
    }

    if (next.m_Mode == "bundled" && manifestExists && !root.empty())
    {
        if (TryRequireNoLinks(root, Fs::path("toolchain.json"), "toolchain manifest"))
        {
            const auto k_Read = ReadBoundedConfined(manifestPath, size_t{4} * 1024 * 1024, root);
            if (k_Read.m_Status == BoundedRead::Status::Ok)
            {
                std::string_view sec;
                bool isObj = false;
                if (ExtractTopLevelSection(k_Read.m_Text, "id", sec, isObj) && !isObj)
                {
                    size_t p = 0;
                    std::string id;
                    if (ParseJsonStringToken(sec, p, id))
                    {
                        next.m_ManifestId = std::move(id);
                    }
                }
                if (ExtractTopLevelSection(k_Read.m_Text, "defaultProfile", sec, isObj) && !isObj)
                {
                    size_t p = 0;
                    std::string profile;
                    if (ParseJsonStringToken(sec, p, profile))
                    {
                        next.m_DefaultProfile = std::move(profile);
                    }
                }
                if (ExtractTopLevelSection(k_Read.m_Text, "llvm", sec, isObj) && isObj)
                {
                    std::vector<std::pair<std::string, std::string>> llvmPairs;
                    if (ExtractObjectStringMap(sec, llvmPairs))
                    {
                        for (const auto& [k_Key, k_Val] : llvmPairs)
                        {
                            if (k_Key == "resourceDir" && SafeRelativeToolPath(k_Val))
                            {
                                next.m_ResourceDirRel = k_Val;
                            }
                        }
                    }
                }
                if (ExtractTopLevelSection(k_Read.m_Text, "tools", sec, isObj) && isObj)
                {
                    std::vector<std::pair<std::string, std::string>> toolPairs;
                    if (ExtractObjectStringMap(sec, toolPairs))
                    {
                        next.m_ManifestValid = true;
                        for (const auto& [k_Key, k_Val] : toolPairs)
                        {
                            if (!SafeRelativeToolPath(k_Val))
                            {
                                continue;
                            }
                            next.m_ToolRels.emplace_back(k_Key, k_Val);
                        }
                    }
                }
            }
        }
    }

    cache = std::move(next);
    return cache;
}

inline auto ResolveBundledToolPath(const CachedBundledState& state, std::string_view roleKey) -> Fs::path
{
    if (state.m_Mode != "bundled" || !state.m_ManifestValid || state.m_Root.empty())
    {
        return {};
    }
    for (const auto& [k_Key, k_Val] : state.m_ToolRels)
    {
        if (k_Key != roleKey)
        {
            continue;
        }
        const Fs::path k_Rel(k_Val);
        if (!TryRequireNoLinks(state.m_Root, k_Rel, "bundled tool"))
        {
            return {};
        }
        std::error_code ec;
        const Fs::path k_Full = state.m_Root / k_Rel;
        const auto k_SymSt = Fs::symlink_status(k_Full, ec);
        if (ec || !Fs::exists(k_SymSt) || Fs::is_symlink(k_SymSt) || !Fs::is_regular_file(k_SymSt))
        {
            return {};
        }
        auto resolved = Regular(k_Full, true);
        if (!resolved.empty() && IsPathInsideRoot(resolved, state.m_Root))
        {
            return resolved;
        }
        return {};
    }
    return {};
}

inline auto ResolveBundledResourceDir(const CachedBundledState& state) -> Fs::path
{
    if (state.m_Mode != "bundled" || state.m_ResourceDirRel.empty() || state.m_Root.empty())
    {
        return {};
    }
    const Fs::path k_Rel(state.m_ResourceDirRel);
    if (!TryRequireNoLinks(state.m_Root, k_Rel, "bundled resource dir"))
    {
        return {};
    }
    std::error_code ec;
    auto canon = Fs::canonical(state.m_Root / k_Rel, ec);
    if (!ec && Fs::is_directory(canon, ec) && !ec && IsPathInsideRoot(canon, state.m_Root))
    {
        return canon;
    }
    return {};
}

inline auto BundledRoleForEnvKey(std::string_view key) noexcept -> const char*
{
    if (key == "AGNI_CLANG")
    {
        return "clang";
    }
    if (key == "AGNI_LLD")
    {
#ifdef _WIN32
        return "lldCoff";
#else
        return "lldElf";
#endif
    }
    if (key == "AGNI_LLVM_AR")
    {
        return "ar";
    }
    if (key == "AGNI_LLVM_SYMBOLIZER")
    {
        return "symbolizer";
    }
    if (key == "AGNI_LLVM_PROFDATA")
    {
        return "profdata";
    }
    if (key == "AGNI_LLVM_COV")
    {
        return "cov";
    }
    return nullptr;
}
} // namespace Detail

inline auto ToolchainModeName() -> std::string_view
{
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "bundled")
    {
        return "bundled";
    }
    if (k_State.m_Mode == "development")
    {
        return "development";
    }
    if (k_State.m_Mode == "invalid")
    {
        return "invalid";
    }
    return "system";
}

inline auto IsBundledToolchain() -> bool
{
    const auto k_State = Detail::LoadBundledState();
    return k_State.m_Mode == "bundled" && k_State.m_ManifestValid;
}

inline auto BundledManifestPath() -> Fs::path
{
    const auto k_State = Detail::LoadBundledState();
    return (k_State.m_Mode == "bundled" && k_State.m_ManifestExists) ? k_State.m_ManifestPath : Fs::path{};
}

inline auto BundledToolchainId() -> std::string
{
    const auto k_State = Detail::LoadBundledState();
    return (k_State.m_Mode == "bundled") ? k_State.m_ManifestId : std::string{};
}

inline auto BundledDefaultProfile() -> std::string
{
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "bundled" && k_State.m_ManifestValid && !k_State.m_DefaultProfile.empty())
    {
        return k_State.m_DefaultProfile;
    }
    return {};
}

inline auto IsBundledManifestBroken() -> bool
{
    const auto k_State = Detail::LoadBundledState();
    return k_State.m_Mode == "invalid" || (k_State.m_Mode == "bundled" && !k_State.m_ManifestValid);
}

inline auto BundledTargetsRoot() -> Fs::path
{
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "bundled" && !k_State.m_Root.empty())
    {
        return k_State.m_Root / "share" / "agni" / "targets";
    }
    return {};
}

inline auto BundledTool(std::string_view roleKey) -> Fs::path
{
    const auto k_State = Detail::LoadBundledState();
    return Detail::ResolveBundledToolPath(k_State, roleKey);
}

inline auto BundledResourceDir() -> Fs::path
{
    const auto k_State = Detail::LoadBundledState();
    return Detail::ResolveBundledResourceDir(k_State);
}

inline auto SelectTool(const char* key, const char* configured, const char* windows, const char* linuxName,
                       const char* bundledRole = nullptr) -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue(key); k_Requested && *k_Requested)
    {
        return Regular(**k_Requested, true);
    }
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "invalid")
    {
        return {};
    }
    if (k_State.m_Mode == "bundled")
    {
        const char* const k_Role = bundledRole ? bundledRole : (key ? Detail::BundledRoleForEnvKey(key) : nullptr);
        if (k_Role)
        {
            return Detail::ResolveBundledToolPath(k_State, k_Role);
        }
        return {};
    }
    if (k_State.m_Mode == "development" && Development())
    {
        return Regular(configured, true);
    }
    if (k_State.m_Mode == "development")
    {
        return {};
    }
#ifdef _WIN32
    (void)linuxName;
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    return k_Root.is_absolute() ? Regular(k_Root / "LLVM" / "bin" / windows, true) : Fs::path{};
#elif defined(__linux__)
    (void)windows;
    if (auto file = Regular(Fs::path("/usr/lib/llvm-23/bin") / linuxName, true); !file.empty())
    {
        return file;
    }
    return Regular(Fs::path("/usr/bin") / (std::string(linuxName) + "-23"), true);
#else
    (void)windows;
    (void)linuxName;
    return {};
#endif
}

inline auto Clang() -> Fs::path
{
    return SelectTool("AGNI_CLANG", AGNI_CLANG_PATH, "clang.exe", "clang", "clang");
}
inline auto Linker() -> Fs::path
{
#ifdef _WIN32
    return SelectTool("AGNI_LLD", AGNI_LINKER_PATH, "lld-link.exe", "ld.lld", "lldCoff");
#else
    return SelectTool("AGNI_LLD", AGNI_LINKER_PATH, "lld-link.exe", "ld.lld", "lldElf");
#endif
}
inline auto GnuLinker(bool coffGnu = false) -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLD"); k_Requested && *k_Requested)
    {
        return Regular(**k_Requested, true);
    }
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "invalid")
    {
        return {};
    }
    if (k_State.m_Mode == "bundled")
    {
        return BundledTool(coffGnu ? "lldMinGW" : "lldElf");
    }
    const char* const k_Name =
#ifdef _WIN32
        "ld.lld.exe";
#else
        "ld.lld";
#endif
    if (k_State.m_Mode == "development" && Development())
    {
        if (const auto k_Clang = Regular(AGNI_CLANG_PATH, true); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
        if (const auto k_Lnk = Regular(AGNI_LINKER_PATH, true); !k_Lnk.empty())
        {
            if (auto file = Regular(k_Lnk.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
        return {};
    }
    if (k_State.m_Mode == "development")
    {
        return {};
    }
#ifdef _WIN32
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    return k_Root.is_absolute() ? Regular(k_Root / "LLVM" / "bin" / k_Name, true) : Fs::path{};
#elif defined(__linux__)
    if (auto file = Regular(Fs::path("/usr/lib/llvm-23/bin") / k_Name, true); !file.empty())
    {
        return file;
    }
    return Regular(Fs::path("/usr/bin") / "ld.lld-23", true);
#else
    return {};
#endif
}
inline auto GnuArchiver() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_LLVM_AR"); k_Requested && *k_Requested)
    {
        return Regular(**k_Requested, true);
    }
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "invalid")
    {
        return {};
    }
    if (k_State.m_Mode == "bundled")
    {
        return BundledTool("ar");
    }
    const char* const k_Name =
#ifdef _WIN32
        "llvm-ar.exe";
#else
        "llvm-ar";
#endif
    if (k_State.m_Mode == "development" && Development())
    {
        if (const auto k_Arch = Regular(AGNI_ARCHIVER_PATH, true);
            !k_Arch.empty() && k_Arch.filename().string().find("llvm-ar") != std::string::npos)
        {
            return k_Arch;
        }
        if (const auto k_Clang = Regular(AGNI_CLANG_PATH, true); !k_Clang.empty())
        {
            if (auto file = Regular(k_Clang.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
        return {};
    }
    if (k_State.m_Mode == "development")
    {
        return {};
    }
#ifdef _WIN32
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    return k_Root.is_absolute() ? Regular(k_Root / "LLVM" / "bin" / k_Name, true) : Fs::path{};
#elif defined(__linux__)
    if (auto file = Regular(Fs::path("/usr/lib/llvm-23/bin") / k_Name, true); !file.empty())
    {
        return file;
    }
    return Regular(Fs::path("/usr/bin") / "llvm-ar-23", true);
#else
    return {};
#endif
}
inline auto Archiver() -> Fs::path
{
#ifdef _WIN32
    return Linker(); // lld-link /lib
#else
    return SelectTool("AGNI_LLVM_AR", AGNI_ARCHIVER_PATH, "", "llvm-ar", "ar");
#endif
}
inline auto Symbolizer() -> Fs::path
{
    return SelectTool("AGNI_LLVM_SYMBOLIZER", AGNI_LLVM_SYMBOLIZER_PATH, "llvm-symbolizer.exe", "llvm-symbolizer",
                      "symbolizer");
}
inline auto SelectSiblingTool(const char* envKey, const char* windows, const char* linuxName,
                              const char* bundledRole = nullptr) -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue(envKey); k_Requested && *k_Requested)
    {
        return Regular(**k_Requested, true);
    }
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "invalid")
    {
        return {};
    }
    if (k_State.m_Mode == "bundled")
    {
        const char* const k_Role =
            bundledRole ? bundledRole : (envKey ? Detail::BundledRoleForEnvKey(envKey) : nullptr);
        if (k_Role)
        {
            return Detail::ResolveBundledToolPath(k_State, k_Role);
        }
        return {};
    }
#ifdef _WIN32
    const char* const k_Name = windows;
#else
    const char* const k_Name = linuxName;
#endif
    const auto k_ProbeNear = [k_Name](const Fs::path& peer) -> Fs::path
    {
        if (peer.empty())
        {
            return {};
        }
        if (const auto k_Leaf = Regular(peer, true); !k_Leaf.empty())
        {
            if (auto file = Regular(k_Leaf.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
        if (const auto k_Canon = Regular(peer); !k_Canon.empty())
        {
            if (auto file = Regular(k_Canon.parent_path() / k_Name, true); !file.empty())
            {
                return file;
            }
        }
        return {};
    };
    if (auto file = k_ProbeNear(Clang()); !file.empty())
    {
        return file;
    }
    if (auto file = k_ProbeNear(Linker()); !file.empty())
    {
        return file;
    }
    return SelectTool(envKey, "", windows, linuxName, bundledRole);
}
inline auto ProfData() -> Fs::path
{
    return SelectSiblingTool("AGNI_LLVM_PROFDATA", "llvm-profdata.exe", "llvm-profdata", "profdata");
}
inline auto LlvmCov() -> Fs::path
{
    return SelectSiblingTool("AGNI_LLVM_COV", "llvm-cov.exe", "llvm-cov", "cov");
}
inline auto Lldb() -> Fs::path
{
    return SelectSiblingTool("AGNI_LLDB", "lldb.exe", "lldb");
}
inline auto LldbDap() -> Fs::path
{
    return SelectSiblingTool("AGNI_LLDB_DAP", "lldb-dap.exe", "lldb-dap");
}

inline auto Library(bool frontend, bool preserveLeaf = false) -> Fs::path
{
    const auto k_SelectFile = [preserveLeaf](const Fs::path& file)
    {
        return Regular(file, preserveLeaf);
    };
    const char* key = frontend ? "AGNI_LIBCLANG" : "AGNI_LLVM_LIBRARY";
    if (const auto k_Requested = TryEnvironmentValue(key); k_Requested && *k_Requested)
    {
        return k_SelectFile(**k_Requested);
    }
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode == "invalid")
    {
        return {};
    }
    if (k_State.m_Mode == "bundled")
    {
        const Fs::path k_Bundled = BundledTool(frontend ? "libclang" : "llvm");
        return k_Bundled.empty() ? Fs::path{} : k_SelectFile(k_Bundled);
    }
    if (k_State.m_Mode == "development" && Development())
    {
        return k_SelectFile(frontend ? AGNI_LIBCLANG_LIBRARY : AGNI_LLVM_LIBRARY);
    }
    if (k_State.m_Mode == "development")
    {
        return {};
    }
#ifdef _WIN32
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_Root = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    if (k_Root.is_absolute())
    {
        return k_SelectFile(k_Root / "LLVM" / "bin" / (frontend ? "libclang.dll" : "LLVM-C.dll"));
    }
#elif defined(__linux__)
    // A versioned prefix may use an unversioned .so symlink. Generic system directories
    // require a major-versioned file. Never pass a bare name to dlopen.
    const Fs::path k_Prefix = "/usr/lib/llvm-23/lib";
    if (auto path = k_SelectFile(k_Prefix / (frontend ? "libclang.so" : "libLLVM.so")); !path.empty())
    {
        return path;
    }
    for (const auto& dir : {k_Prefix, Fs::path("/usr/lib/x86_64-linux-gnu"), Fs::path("/usr/lib")})
    {
        for (const auto* name :
             {frontend ? "libclang-23.so" : "libLLVM-23.so", frontend ? "libclang-23.so.1" : "libLLVM-23.so.1",
              frontend ? "libclang.so.23.1" : "libLLVM.so.23.1", frontend ? "libclang.so.23" : "libLLVM.so.23"})
        {
            if (auto path = k_SelectFile(dir / name); !path.empty())
            {
                return path;
            }
        }
    }
#endif
    return {};
}

inline auto UseCapturedSdk() -> bool
{
    const auto k_State = Detail::LoadBundledState();
    if (k_State.m_Mode != "development" || !Development())
    {
        return false;
    }
    const auto k_SameDriver = [](const char* key, const char* configured)
    {
        const auto k_Value = TryEnvironmentValue(key);
        return !k_Value || !*k_Value || (!(*k_Value)->empty() && Fs::path(**k_Value) == Fs::path(configured));
    };
    return k_SameDriver("AGNI_CLANG", AGNI_CLANG_PATH) && k_SameDriver("AGNI_LLD", AGNI_LINKER_PATH);
}

inline auto Identity(const Fs::path& file) -> std::string
{
    if (file.empty())
    {
        return "missing";
    }
    std::error_code ec;
    const auto k_Size = Fs::file_size(file, ec);
    if (ec)
    {
        return "missing";
    }
    const auto k_Stamp = Fs::last_write_time(file, ec);
    return ec ? "missing"
              : file.string() + "\n" + std::to_string(k_Size) + "\n" +
                    std::to_string(k_Stamp.time_since_epoch().count());
}

inline auto LoadedIdentity() -> std::string
{
    return Identity(Library(false)) + "\n" + Identity(Library(true));
}

// CMake records a delta against the plain link. Reuse its flag order but locate
// compiler-rt beside the selected host Clang. LLVM's two supported x64 layouts
// differ in where they encode the target (directory or filename).
inline auto ClangResourceDir() -> Fs::path
{
    if (!IsExplicitEnvSet("AGNI_CLANG"))
    {
        if (const auto k_Bundled = BundledResourceDir(); !k_Bundled.empty())
        {
            return k_Bundled;
        }
    }
    const auto k_Driver = Regular(Clang());
    return k_Driver.empty() ? Fs::path{} : k_Driver.parent_path().parent_path() / "lib/clang/23";
}

inline auto ResourceRoot() -> Fs::path
{
    const auto k_ResDir = ClangResourceDir();
    return k_ResDir.empty() ? Fs::path{} : k_ResDir / "lib";
}

inline auto RuntimeFile(const Fs::path& captured) -> Fs::path
{
    if (captured.empty() || UseCapturedSdk())
    {
        return captured;
    }
    const auto k_Root = ResourceRoot();
    if (k_Root.empty())
    {
        return {};
    }
    const auto k_Name = captured.filename().string();
#ifdef _WIN32
    for (const auto* dir : {"windows", "x86_64-pc-windows-msvc"})
    {
        if (auto file = Regular(k_Root / dir / k_Name); !file.empty())
        {
            return file;
        }
    }
#else
    auto generic = k_Name;
    if (const auto k_Pos = generic.find("-x86_64."); k_Pos != std::string::npos)
    {
        generic.erase(k_Pos, 7);
    }
    if (auto file = Regular(k_Root / "x86_64-unknown-linux-gnu" / generic); !file.empty())
    {
        return file;
    }
    if (auto file = Regular(k_Root / "x86_64-pc-linux-gnu" / generic); !file.empty())
    {
        return file;
    }
    if (const auto k_Pos = generic.rfind(".a"); k_Pos != std::string::npos)
    {
        return Regular(k_Root / "linux" / generic.insert(k_Pos, "-x86_64"));
    }
#endif
    return {};
}

inline auto ProfileRuntime() -> Fs::path
{
    if (const auto k_Requested = TryEnvironmentValue("AGNI_PROFILE_RUNTIME");
        k_Requested && *k_Requested && !(*k_Requested)->empty())
    {
        return Regular(**k_Requested);
    }
    const auto k_Root = ResourceRoot();
#ifdef _WIN32
    if (!k_Root.empty())
    {
        for (const auto* candidate : {"windows/clang_rt.profile-x86_64.lib",
                                      "x86_64-pc-windows-msvc/clang_rt.profile.lib", "windows/clang_rt.profile.lib"})
        {
            if (auto file = Regular(k_Root / candidate); !file.empty())
            {
                return file;
            }
        }
    }
    if (const auto k_Mode = ToolchainModeName(); k_Mode == "bundled" || k_Mode == "invalid")
    {
        return {};
    }
    const auto k_RootEnv = TryEnvironmentValue("ProgramFiles");
    const Fs::path k_ProgramFiles = (k_RootEnv && *k_RootEnv) ? **k_RootEnv : std::string{};
    if (k_ProgramFiles.is_absolute())
    {
        return Regular(k_ProgramFiles / "LLVM" / "lib" / "clang" / "23" / "lib" / "windows" /
                       "clang_rt.profile-x86_64.lib");
    }
#elif defined(__linux__)
    if (!k_Root.empty())
    {
        for (const auto* candidate :
#if defined(__aarch64__) || defined(_M_ARM64)
             {"aarch64-unknown-linux-gnu/libclang_rt.profile.a", "aarch64-pc-linux-gnu/libclang_rt.profile.a",
              "linux/libclang_rt.profile-aarch64.a"})
#else
             {"x86_64-unknown-linux-gnu/libclang_rt.profile.a", "x86_64-pc-linux-gnu/libclang_rt.profile.a",
              "linux/libclang_rt.profile-x86_64.a"})
#endif
        {
            if (auto file = Regular(k_Root / candidate); !file.empty())
            {
                return file;
            }
        }
    }
#else
    (void)k_Root;
#endif
    return {};
}

inline auto SanitizerArgument(std::string_view captured) -> std::optional<std::string>
{
    if (UseCapturedSdk())
    {
        return std::string(captured);
    }
    std::string_view prefix;
    for (const auto k_Marker : {"-wholearchive:", "--dynamic-list="})
    {
        if (captured.starts_with(k_Marker))
        {
            prefix = k_Marker;
            captured.remove_prefix(prefix.size());
            break;
        }
    }
    const Fs::path k_Path(captured);
    if (!k_Path.is_absolute())
    {
        return std::string(prefix) + std::string(captured);
    }
    auto const k_File = RuntimeFile(k_Path);
    if (k_File.empty())
    {
        return std::nullopt;
    }
    return std::string(prefix) + k_File.string();
}

inline auto SanitizerAvailable(const char* const* args) -> bool
{
    if (!*args)
    {
        return false;
    }
    for (; *args; ++args)
    {
        if (!SanitizerArgument(*args))
        {
            return false;
        }
    }
    return true;
}

// A timing report must never cause the first load of LLVM.
inline auto IsLlvmMapped() -> bool
{
    return IsLibraryMapped(Library(false));
}
} // namespace Agni::NativeTools
