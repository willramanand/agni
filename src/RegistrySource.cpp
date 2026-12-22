#include "RegistrySource.hpp"

#include "package/Error.hpp"
#include "package/registry/Common.hpp"
#include "package/registry/HttpClient.hpp"
#include "package/registry/TarArchive.hpp"
#include "platform/Environment.hpp"
#include "TomlInclude.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::Project
{
namespace Fs = std::filesystem;

namespace RegistryInternal
{

auto Shown(std::string_view text) -> std::string
{
    std::string out(text.substr(0, 256));
    std::replace_if(
        out.begin(), out.end(),
        [](char c)
        {
            const auto k_B = static_cast<unsigned char>(c);
            return c != '\n' && (k_B < 0x20 || k_B == 0x7f || k_B > 0x7f);
        },
        '?');
    return out;
}

auto IsLowerHex64(std::string_view text) -> bool
{
    return text.size() == 64 && std::all_of(text.begin(), text.end(),
                                            [](char c)
                                            {
                                                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                                            });
}

auto ValidBearerTokenSyntax(std::string_view token) -> bool
{
    if (token.empty() || token.size() > 512)
    {
        return false;
    }
    return std::all_of(token.begin(), token.end(),
                       [](char c)
                       {
                           const auto k_B = static_cast<unsigned char>(c);
                           return k_B > 0x20 && k_B < 0x7f;
                       });
}

auto UrlDecode(std::string_view in) -> std::string
{
    std::string out;
    out.reserve(in.size());
    auto const k_Hex = [](char c) -> int
    {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f')
        {
            return 10 + (c - 'a');
        }
        if (c >= 'A' && c <= 'F')
        {
            return 10 + (c - 'A');
        }
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] == '%' && i + 2 < in.size())
        {
            const int k_Hi = k_Hex(in[i + 1]);
            const int k_Lo = k_Hex(in[i + 2]);
            if (k_Hi >= 0 && k_Lo >= 0)
            {
                out.push_back(static_cast<char>((static_cast<unsigned>(k_Hi) << 4U) | static_cast<unsigned>(k_Lo)));
                i += 2;
                continue;
            }
        }
        else if (in[i] == '+')
        {
            out.push_back(' ');
            continue;
        }
        out.push_back(in[i]);
    }
    return out;
}

auto UrlEncode(std::string_view in) -> std::string
{
    static constexpr char k_Hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() + 16);
    for (char const k_Ch : in)
    {
        const auto k_B = static_cast<unsigned char>(k_Ch);
        if ((k_B >= 'a' && k_B <= 'z') || (k_B >= 'A' && k_B <= 'Z') || (k_B >= '0' && k_B <= '9') || k_B == '-' ||
            k_B == '_' || k_B == '.' || k_B == '~')
        {
            out.push_back(static_cast<char>(k_B));
        }
        else
        {
            out.push_back('%');
            out.push_back(k_Hex[(static_cast<unsigned>(k_B) >> 4U) & 0xFU]);
            out.push_back(k_Hex[k_B & 0xFU]);
        }
    }
    return out;
}

} // namespace RegistryInternal

namespace
{

constexpr std::string_view k_DefaultRegUrl = "https://pkg.agnilang.org";
constexpr size_t k_MaxRegistryUrlBytes = 2048;

using RegistryInternal::AbsAgniEnvPath;
using RegistryInternal::AbsEnvPath;
using RegistryInternal::AllowInsecureRegistry;
using RegistryInternal::AtomicWriteText;
using RegistryInternal::CheckCredentialsPermissions;
using RegistryInternal::HydrateConfigJson;
using RegistryInternal::IsLoopbackHttp;
using RegistryInternal::RegError;
using RegistryInternal::Shown;
using RegistryInternal::ValidBearerTokenSyntax;

struct ConfiguredRegistryEntry
{
    RegistryConfig m_Cfg;
    bool m_HasApi = false;
    bool m_HasIndex = false;
    bool m_HasDl = false;
};

auto ReadConfigTable(const Fs::path& cfgPath, std::string& defaultReg,
                     std::map<std::string, ConfiguredRegistryEntry>& named) -> std::expected<void, Error>
{
    std::error_code ec;
    if (!Fs::is_regular_file(cfgPath, ec))
    {
        return {};
    }
    std::ifstream const k_In(cfgPath, std::ios::binary);
    if (!k_In)
    {
        return {};
    }
    std::ostringstream ss;
    ss << k_In.rdbuf();
    auto tblRes = Agni::TryParseToml(ss.str(), cfgPath.string());
    if (!tblRes)
    {
        return RegError("PKG0001", "invalid TOML in " + cfgPath.string() + ": " + tblRes.error().m_Description);
    }
    const toml::table& tbl = *tblRes;
    const auto* regs = tbl["registries"].as_table();
    if (!regs)
    {
        return {};
    }
    for (const auto& [key, node] : *regs)
    {
        const std::string k_K(key.str());
        if (k_K == "default")
        {
            if (const auto* s = node.as_string())
            {
                defaultReg = s->get();
            }
            else
            {
                return RegError("PKG0001", "[registries].default must be a string in " + cfgPath.string());
            }
            continue;
        }
        ConfiguredRegistryEntry entry;
        entry.m_Cfg.m_Name = k_K;
        if (const auto* s = node.as_string())
        {
            if (!ValidRegistryUrl(s->get()))
            {
                return RegError("PKG0001", "invalid URL for [registries." + k_K + "]");
            }
            entry.m_Cfg.m_CanonicalUrl = CanonicalRegistryUrl(s->get());
            entry.m_Cfg.m_ApiUrl = entry.m_Cfg.m_CanonicalUrl + "/api/v1";
            entry.m_Cfg.m_IndexUrl = entry.m_Cfg.m_CanonicalUrl + "/index";
            entry.m_Cfg.m_DlUrl = entry.m_Cfg.m_CanonicalUrl + "/archives";
        }
        else if (const auto* sub = node.as_table())
        {
            const auto k_StrOr = [&](const char* fld) -> std::expected<std::string, Error>
            {
                if (const auto* sv = (*sub)[fld].as_string())
                {
                    if (!ValidRegistryUrl(sv->get()))
                    {
                        return RegError("PKG0001", "invalid " + std::string(fld) + " URL for [registries." + k_K + "]");
                    }
                    return CanonicalRegistryUrl(sv->get());
                }
                return std::string{};
            };
            auto api = k_StrOr("api");
            if (!api)
            {
                return std::unexpected(api.error());
            }
            auto idx = k_StrOr("index");
            if (!idx)
            {
                return std::unexpected(idx.error());
            }
            auto dl = k_StrOr("dl");
            if (!dl)
            {
                return std::unexpected(dl.error());
            }
            auto url = k_StrOr("url");
            if (!url)
            {
                return std::unexpected(url.error());
            }
            entry.m_Cfg.m_ApiUrl = std::move(*api);
            entry.m_Cfg.m_IndexUrl = std::move(*idx);
            entry.m_Cfg.m_DlUrl = std::move(*dl);
            entry.m_Cfg.m_CanonicalUrl = std::move(*url);
            entry.m_HasApi = !entry.m_Cfg.m_ApiUrl.empty();
            entry.m_HasIndex = !entry.m_Cfg.m_IndexUrl.empty();
            entry.m_HasDl = !entry.m_Cfg.m_DlUrl.empty();
            if (entry.m_Cfg.m_CanonicalUrl.empty())
            {
                if (!entry.m_Cfg.m_ApiUrl.empty())
                {
                    entry.m_Cfg.m_CanonicalUrl = entry.m_Cfg.m_ApiUrl.ends_with("/api/v1")
                                                     ? entry.m_Cfg.m_ApiUrl.substr(0, entry.m_Cfg.m_ApiUrl.size() - 7)
                                                     : entry.m_Cfg.m_ApiUrl;
                }
                else if (!entry.m_Cfg.m_IndexUrl.empty())
                {
                    entry.m_Cfg.m_CanonicalUrl =
                        entry.m_Cfg.m_IndexUrl.ends_with("/index")
                            ? entry.m_Cfg.m_IndexUrl.substr(0, entry.m_Cfg.m_IndexUrl.size() - 6)
                            : entry.m_Cfg.m_IndexUrl;
                }
                else
                {
                    return RegError("PKG0001", "[registries." + k_K + "] requires `url` or `api`/`index`");
                }
            }
            if (entry.m_Cfg.m_ApiUrl.empty())
            {
                entry.m_Cfg.m_ApiUrl = entry.m_Cfg.m_CanonicalUrl + "/api/v1";
            }
            if (entry.m_Cfg.m_IndexUrl.empty())
            {
                entry.m_Cfg.m_IndexUrl = entry.m_Cfg.m_CanonicalUrl + "/index";
            }
            if (entry.m_Cfg.m_DlUrl.empty())
            {
                entry.m_Cfg.m_DlUrl = entry.m_Cfg.m_CanonicalUrl + "/archives";
            }
        }
        else
        {
            return RegError("PKG0001", "[registries." + k_K + "] must be a string or table");
        }
        named[k_K] = std::move(entry);
    }
    return {};
}

} // namespace

auto DefaultRegistryUrl() -> std::string_view
{
    return k_DefaultRegUrl;
}

auto TryRegistryConfigDir() -> std::expected<Fs::path, Error>
{
    if (const auto k_Cfg = AbsAgniEnvPath("CONFIG_DIR"))
    {
        return *k_Cfg;
    }
    if (const auto k_Home = AbsAgniEnvPath("HOME"))
    {
        return *k_Home;
    }
#ifdef _WIN32
    if (const auto k_Appdata = AbsEnvPath("APPDATA"))
    {
        return *k_Appdata / "agni";
    }
    if (const auto k_Local = AbsEnvPath("LOCALAPPDATA"))
    {
        return *k_Local / "agni";
    }
#else
    if (const auto k_Xdg = AbsEnvPath("XDG_CONFIG_HOME"))
    {
        return *k_Xdg / "agni";
    }
    if (const auto k_Home = AbsEnvPath("HOME"))
    {
        return *k_Home / ".config" / "agni";
    }
#endif
    return RegError("PKG0002", "cannot locate registry config directory; set AGNI_CONFIG_DIR or AGNI_HOME");
}

auto TryRegistryCacheRoot() -> std::expected<Fs::path, Error>
{
    auto root = TryGitCacheRoot();
    if (!root)
    {
        return std::unexpected(root.error());
    }
    return root->parent_path() / "registry";
}

auto CanonicalRegistryUrl(std::string_view url) -> std::string
{
    std::string out(url);
    while (out.size() > 8 && out.back() == '/')
    {
        out.pop_back();
    }
    return out;
}

auto ValidRegistryUrl(std::string_view url) -> bool
{
    if (url.empty() || url.size() > k_MaxRegistryUrlBytes)
    {
        return false;
    }
    for (char const k_C : url)
    {
        const auto k_B = static_cast<unsigned char>(k_C);
        if (k_B <= 0x20 || k_B >= 0x7f || k_C == '\\' || k_C == '@' || k_C == '#' || k_C == '?' ||
            ((k_C == '[' || k_C == ']') && !url.starts_with("http://[")))
        {
            return false;
        }
    }
    if (url.starts_with("https://"))
    {
        const auto k_Rest = url.substr(8);
        const auto k_Slash = k_Rest.find('/');
        const auto k_Host = k_Slash == std::string_view::npos ? k_Rest : k_Rest.substr(0, k_Slash);
        return !k_Host.empty() && k_Host.front() != '.' && k_Host.front() != ':';
    }
    if (url.starts_with("http://"))
    {
        return AllowInsecureRegistry() && IsLoopbackHttp(url.substr(7));
    }
    return false;
}

auto ValidRegistryPackageName(std::string_view name) -> bool
{
    if (name.empty() || name.size() > 64)
    {
        return false;
    }
    if (name.front() < 'a' || name.front() > 'z')
    {
        return false;
    }
    if (name.back() == '-' || name.back() == '_')
    {
        return false;
    }
    if (name.find("--") != std::string_view::npos || name.find("__") != std::string_view::npos)
    {
        return false;
    }
    for (char const k_C : name)
    {
        if ((k_C < 'a' || k_C > 'z') && (k_C < '0' || k_C > '9') && k_C != '-' && k_C != '_')
        {
            return false;
        }
    }
    static const std::set<std::string_view> k_Reserved = {"std", "core", "c", "main", "test", "agni"};
    return !k_Reserved.contains(name);
}

auto CanonicalPackageName(std::string_view name) -> std::string
{
    std::string out(name);
    for (char& c : out)
    {
        if (c == '-')
        {
            c = '_';
        }
    }
    return out;
}

auto TrySparseIndexRelpath(std::string_view pkgName) -> std::expected<std::string, Error>
{
    if (!ValidRegistryPackageName(pkgName))
    {
        return RegError("PKG0001", "invalid registry package name: " + Shown(pkgName));
    }
    const std::string k_Name(pkgName);
    if (k_Name.size() == 1)
    {
        return "index/1/" + k_Name;
    }
    if (k_Name.size() == 2)
    {
        return "index/2/" + k_Name;
    }
    if (k_Name.size() == 3)
    {
        return "index/3/" + k_Name.substr(0, 1) + "/" + k_Name;
    }
    return "index/" + k_Name.substr(0, 2) + "/" + k_Name.substr(2, 2) + "/" + k_Name;
}

auto TryResolveRegistryConfig(const Fs::path& projectRoot, const std::string& nameOrUrl, bool offline,
                              bool allowRemoteConfig) -> std::expected<RegistryConfig, Error>
{
    std::string chosenDefault(k_DefaultRegUrl);
    std::map<std::string, ConfiguredRegistryEntry> named;

    const auto k_CfgDir = TryRegistryConfigDir();
    if (!k_CfgDir)
    {
        return std::unexpected(k_CfgDir.error());
    }
    if (auto ok = ReadConfigTable(*k_CfgDir / "config.toml", chosenDefault, named); !ok)
    {
        return std::unexpected(ok.error());
    }
    if (!projectRoot.empty())
    {
        std::error_code ec;
        const Fs::path k_AgniCfg = projectRoot / ".agni" / "config.toml";
        if (Fs::is_regular_file(k_AgniCfg, ec))
        {
            if (auto ok = ReadConfigTable(k_AgniCfg, chosenDefault, named); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }

    std::string key = nameOrUrl;
    if (key.empty())
    {
        const auto k_EnvUrl = TryAgniEnv("REGISTRY_URL");
        if (!k_EnvUrl)
        {
            return RegError("PKG0002", k_EnvUrl.error());
        }
        if (*k_EnvUrl && !(*k_EnvUrl)->empty())
        {
            key = **k_EnvUrl;
        }
        else
        {
            key = chosenDefault;
        }
    }

    if (const auto k_It = named.find(key); k_It != named.end())
    {
        RegistryConfig cfg = k_It->second.m_Cfg;
        cfg.m_FillApi = !k_It->second.m_HasApi;
        cfg.m_FillIndex = !k_It->second.m_HasIndex;
        cfg.m_FillDl = !k_It->second.m_HasDl;
        const bool k_DoRemote = allowRemoteConfig && !offline;
        if (k_DoRemote || offline)
        {
            if (auto ok = HydrateConfigJson(cfg, offline, k_DoRemote, cfg.m_FillApi, cfg.m_FillIndex, cfg.m_FillDl);
                !ok)
            {
                return std::unexpected(ok.error());
            }
        }
        cfg.m_ConfigHydrated = k_DoRemote || (!cfg.m_FillApi && !cfg.m_FillIndex && !cfg.m_FillDl);
        return cfg;
    }

    if (!ValidRegistryUrl(key))
    {
        return RegError("PKG0001", "invalid or unconfigured registry: " + Shown(key));
    }
    const std::string k_CanonKey = CanonicalRegistryUrl(key);
    for (const auto& [k_Alias, k_Entry] : named)
    {
        (void)k_Alias;
        if (k_Entry.m_Cfg.m_CanonicalUrl == k_CanonKey)
        {
            RegistryConfig cfg = k_Entry.m_Cfg;
            cfg.m_FillApi = !k_Entry.m_HasApi;
            cfg.m_FillIndex = !k_Entry.m_HasIndex;
            cfg.m_FillDl = !k_Entry.m_HasDl;
            const bool k_DoRemote = allowRemoteConfig && !offline;
            if (k_DoRemote || offline)
            {
                if (auto ok = HydrateConfigJson(cfg, offline, k_DoRemote, cfg.m_FillApi, cfg.m_FillIndex, cfg.m_FillDl);
                    !ok)
                {
                    return std::unexpected(ok.error());
                }
            }
            cfg.m_ConfigHydrated = k_DoRemote || (!cfg.m_FillApi && !cfg.m_FillIndex && !cfg.m_FillDl);
            return cfg;
        }
    }

    RegistryConfig cfg;
    cfg.m_CanonicalUrl = k_CanonKey;
    cfg.m_ApiUrl = cfg.m_CanonicalUrl + "/api/v1";
    cfg.m_IndexUrl = cfg.m_CanonicalUrl + "/index";
    cfg.m_DlUrl = cfg.m_CanonicalUrl + "/archives";
    const bool k_DoRemote = allowRemoteConfig && !offline;
    if (k_DoRemote || offline)
    {
        if (auto ok = HydrateConfigJson(cfg, offline, k_DoRemote); !ok)
        {
            return std::unexpected(ok.error());
        }
    }
    cfg.m_ConfigHydrated = k_DoRemote;
    return cfg;
}

auto TryLoadRegistryToken(const RegistryConfig& cfg) -> std::expected<std::optional<std::string>, Error>
{
    const auto k_EnvTok = TryAgniEnv("REGISTRY_TOKEN");
    if (!k_EnvTok)
    {
        return RegError("PKG0003", k_EnvTok.error());
    }
    if (*k_EnvTok && !(*k_EnvTok)->empty())
    {
        if (!ValidBearerTokenSyntax(**k_EnvTok))
        {
            return RegError("PKG0003", "AGNI_REGISTRY_TOKEN contains invalid token characters");
        }
        return *k_EnvTok;
    }
    const auto k_CfgDir = TryRegistryConfigDir();
    if (!k_CfgDir)
    {
        return std::unexpected(k_CfgDir.error());
    }
    const Fs::path k_CredPath = *k_CfgDir / "credentials.toml";
    std::error_code ec;
    if (!Fs::is_regular_file(k_CredPath, ec))
    {
        return std::optional<std::string>{std::nullopt};
    }
    if (auto ok = CheckCredentialsPermissions(k_CredPath); !ok)
    {
        return std::unexpected(ok.error());
    }
    std::ifstream const k_In(k_CredPath, std::ios::binary);
    if (!k_In)
    {
        return RegError("PKG0003", "cannot read credentials file " + k_CredPath.string());
    }
    std::ostringstream ss;
    ss << k_In.rdbuf();
    auto tblRes = Agni::TryParseToml(ss.str(), k_CredPath.string());
    if (!tblRes)
    {
        return RegError("PKG0003", "invalid TOML in " + k_CredPath.string() + ": " + tblRes.error().m_Description);
    }
    const toml::table& tbl = *tblRes;
    const auto* regs = tbl["registries"].as_table();
    if (!regs)
    {
        return std::optional<std::string>{std::nullopt};
    }
    const auto* entry = (*regs)[cfg.m_CanonicalUrl].as_table();
    if (!entry)
    {
        return std::optional<std::string>{std::nullopt};
    }
    if (const auto* tok = (*entry)["token"].as_string())
    {
        if (!ValidBearerTokenSyntax(tok->get()))
        {
            return RegError("PKG0003", "stored token in credentials.toml is malformed");
        }
        return std::optional<std::string>(tok->get());
    }
    return std::optional<std::string>{std::nullopt};
}

auto TrySaveRegistryToken(const RegistryConfig& cfg, const std::string& token) -> std::expected<void, Error>
{
    if (!ValidBearerTokenSyntax(token))
    {
        return RegError("PKG0001", "registry token must be printable ASCII without whitespace");
    }
    const auto k_CfgDir = TryRegistryConfigDir();
    if (!k_CfgDir)
    {
        return std::unexpected(k_CfgDir.error());
    }
    const Fs::path k_CredPath = *k_CfgDir / "credentials.toml";
    std::error_code ec;
    toml::table rootTbl;
    if (Fs::is_regular_file(k_CredPath, ec))
    {
        if (auto ok = CheckCredentialsPermissions(k_CredPath); !ok)
        {
            return std::unexpected(ok.error());
        }
        std::ifstream const k_In(k_CredPath, std::ios::binary);
        if (k_In)
        {
            std::ostringstream ss;
            ss << k_In.rdbuf();
            if (auto parsed = Agni::TryParseToml(ss.str(), k_CredPath.string()))
            {
                rootTbl = std::move(*parsed);
            }
            else
            {
                rootTbl = toml::table{};
            }
        }
    }
    if (!rootTbl["registries"].is_table())
    {
        rootTbl.insert_or_assign("registries", toml::table{});
    }
    auto* regs = rootTbl["registries"].as_table();
    regs->insert_or_assign(cfg.m_CanonicalUrl, toml::table{{"token", token}});
    std::ostringstream out;
    out << rootTbl << '\n';
    return AtomicWriteText(k_CredPath, out.str(), true);
}

auto TryRemoveRegistryToken(const RegistryConfig& cfg) -> std::expected<bool, Error>
{
    const auto k_CfgDir = TryRegistryConfigDir();
    if (!k_CfgDir)
    {
        return std::unexpected(k_CfgDir.error());
    }
    const Fs::path k_CredPath = *k_CfgDir / "credentials.toml";
    std::error_code ec;
    if (!Fs::is_regular_file(k_CredPath, ec))
    {
        return false;
    }
    if (auto ok = CheckCredentialsPermissions(k_CredPath); !ok)
    {
        return std::unexpected(ok.error());
    }
    std::ifstream in(k_CredPath, std::ios::binary);
    if (!in)
    {
        return RegError("PKG0003", "cannot read credentials file " + k_CredPath.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    in.close();
    auto rootTblRes = Agni::TryParseToml(ss.str(), k_CredPath.string());
    if (!rootTblRes)
    {
        return RegError("PKG0003", "invalid TOML in " + k_CredPath.string() + ": " + rootTblRes.error().m_Description);
    }
    toml::table rootTbl = std::move(*rootTblRes);
    auto* regs = rootTbl["registries"].as_table();
    if (!regs || !regs->contains(cfg.m_CanonicalUrl))
    {
        return false;
    }
    regs->erase(cfg.m_CanonicalUrl);
    std::ostringstream out;
    out << rootTbl << '\n';
    if (auto ok = AtomicWriteText(k_CredPath, out.str(), true); !ok)
    {
        return std::unexpected(ok.error());
    }
    return true;
}

auto TryUnpackVerifiedTarGz(const std::vector<uint8_t>& bytes, const Fs::path& stagingDir) -> std::expected<void, Error>
{
    return RegistryInternal::UnpackTarGzVerified(bytes, stagingDir);
}

auto TryPackPackageTarGz(const Fs::path& packageRoot) -> std::expected<PackedArchive, Error>
{
    return RegistryInternal::PackTarGzDeterministic(packageRoot);
}

} // namespace Agni::Project
