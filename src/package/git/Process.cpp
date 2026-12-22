#include "package/git/Internal.hpp"

#include "base/Hash.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Agni::Project
{
namespace GitInternal
{

// H5.5 rule: fetched names and git's own messages are untrusted text in a diagnostic; shown as
// at most 256 bytes of printable ASCII (other bytes become '?').
auto Shown(std::string_view text) -> std::string
{
    std::string result(text.substr(0, 256));
    std::replace_if(
        result.begin(), result.end(),
        [](char c)
        {
            return c != '\n' &&
                   (static_cast<unsigned char>(c) < 0x20 || c == 0x7f || static_cast<unsigned char>(c) > 0x7f);
        },
        '?');
    return result;
}

auto LowerHex(std::string_view text) -> bool
{
    return std::all_of(text.begin(), text.end(),
                       [](char c)
                       {
                           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                       });
}

auto IsDigits(std::string_view s) -> bool
{
    return !s.empty() && std::all_of(s.begin(), s.end(),
                                     [](char c)
                                     {
                                         return c >= '0' && c <= '9';
                                     });
}

auto Registry() -> std::map<Fs::path, GitSource>&
{
    static std::map<Fs::path, GitSource> sources;
    return sources;
}

auto AbsoluteEnvironment(const char* name) -> std::optional<Fs::path>
{
    const auto k_Value = TryEnvironmentValue(name);
    if (!k_Value || !*k_Value || (*k_Value)->empty())
    {
        return std::nullopt;
    }
    Fs::path path(**k_Value);
    return path.is_absolute() ? std::optional<Fs::path>(path) : std::nullopt;
}

auto AbsoluteAgniEnvPath(const char* suffix) -> std::optional<Fs::path>
{
    const auto k_Value = TryAgniEnv(suffix);
    if (!k_Value || !*k_Value || (*k_Value)->empty())
    {
        return std::nullopt;
    }
    Fs::path path(**k_Value);
    return path.is_absolute() ? std::optional<Fs::path>(path) : std::nullopt;
}

// AGNI_GIT (fallback CRUX_GIT) names the program; otherwise the first `git` on PATH. The spawn
// helpers take a path (no shell, no PATH search), so the lookup is ours.
auto GitProgram() -> std::expected<std::string, Error>
{
    if (const auto k_Chosen = AbsoluteAgniEnvPath("GIT"))
    {
        return k_Chosen->string();
    }
#ifdef _WIN32
    constexpr char k_Separator = ';';
    constexpr const char* k_Name = "git.exe";
#else
    constexpr char k_Separator = ':';
    constexpr const char* k_Name = "git";
#endif
    const auto k_PathVal = TryEnvironmentValue("PATH");
    if (!k_PathVal)
    {
        return GitError("PKG0002", k_PathVal.error());
    }
    const auto k_Path = k_PathVal->value_or(std::string{});
    for (size_t start = 0; start <= k_Path.size();)
    {
        auto end = k_Path.find(k_Separator, start);
        if (end == std::string::npos)
        {
            end = k_Path.size();
        }
        const auto k_Directory = k_Path.substr(start, end - start);
        start = end + 1;
        if (k_Directory.empty())
        {
            continue;
        }
        std::error_code error;
        const auto k_Candidate = Fs::path(k_Directory) / k_Name;
        if (k_Candidate.is_absolute() && Fs::is_regular_file(k_Candidate, error))
        {
            return k_Candidate.string();
        }
    }
    return GitError("PKG0002", "git dependencies need a git program on PATH (or an absolute AGNI_GIT)");
}

// Repository-locating variables git exports to its hooks, and the variables that inject
// configuration (`git -c` from a parent git, GIT_CONFIG_COUNT / _KEY_n / _VALUE_n); a child
// must not inherit them.
auto GitLocationVariables() -> const std::vector<std::string>&
{
    static const std::vector<std::string> k_Names = {"GIT_DIR",
                                                     "GIT_WORK_TREE",
                                                     "GIT_INDEX_FILE",
                                                     "GIT_COMMON_DIR",
                                                     "GIT_OBJECT_DIRECTORY",
                                                     "GIT_ALTERNATE_OBJECT_DIRECTORIES",
                                                     "GIT_NAMESPACE",
                                                     "GIT_CEILING_DIRECTORIES",
                                                     "GIT_DISCOVERY_ACROSS_FILESYSTEM",
                                                     "GIT_PREFIX",
                                                     "GIT_CONFIG",
                                                     "GIT_CONFIG_PARAMETERS",
                                                     "GIT_CONFIG_COUNT",
                                                     "GIT_CONFIG_SYSTEM",
                                                     "GIT_ALLOW_PROTOCOL"};
    return k_Names;
}

// D-B18: git runs with a clean configuration. System and user config files are never read directly
// by fetch/ls-remote (no arbitrary hooks path, alias, filter, or default insteadOf). For https://
// remotes, RunGit writes only explicit Tier 1 tokens or allowlisted Tier 2/3 keys into m_Config.
// Git never prompts on the terminal; ssh keys/agents still work because they are not git config.
auto GitCleanConfiguration(const Scratch& where) -> std::vector<std::pair<std::string, std::string>>
{
    return {{"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", where.m_Config.string()}, {"GIT_TERMINAL_PROMPT", "0"}};
}

namespace
{

auto AsciiLowerChar(char c) -> char
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

auto AsciiLower(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        out.push_back(AsciiLowerChar(k_C));
    }
    return out;
}

auto StartsWithIgnoreCase(std::string_view text, std::string_view prefix) -> bool
{
    if (text.size() < prefix.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (AsciiLowerChar(text[i]) != AsciiLowerChar(prefix[i]))
        {
            return false;
        }
    }
    return true;
}

auto EndsWithIgnoreCase(std::string_view text, std::string_view suffix) -> bool
{
    if (text.size() < suffix.size())
    {
        return false;
    }
    const size_t k_Offset = text.size() - suffix.size();
    for (size_t i = 0; i < suffix.size(); ++i)
    {
        if (AsciiLowerChar(text[k_Offset + i]) != AsciiLowerChar(suffix[i]))
        {
            return false;
        }
    }
    return true;
}

auto HasControlChar(std::string_view text) -> bool
{
    return std::any_of(text.begin(), text.end(),
                       [](char c)
                       {
                           const auto k_Byte = static_cast<unsigned char>(c);
                           return k_Byte < 0x20 || k_Byte == 0x7f;
                       });
}

auto EscapeGitConfigString(std::string_view text) -> std::string
{
    std::string out;
    out.reserve(text.size());
    for (const char k_C : text)
    {
        if (k_C == '\\' || k_C == '"')
        {
            out.push_back('\\');
        }
        out.push_back(k_C);
    }
    return out;
}

auto Base64Encode(std::string_view input) -> std::string
{
    static constexpr char k_Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= input.size())
    {
        const uint32_t k_Triple = (static_cast<uint32_t>(static_cast<unsigned char>(input[i])) << 16U) |
                                  (static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1])) << 8U) |
                                  static_cast<uint32_t>(static_cast<unsigned char>(input[i + 2]));
        out.push_back(k_Alphabet[(k_Triple >> 18U) & 0x3fU]);
        out.push_back(k_Alphabet[(k_Triple >> 12U) & 0x3fU]);
        out.push_back(k_Alphabet[(k_Triple >> 6U) & 0x3fU]);
        out.push_back(k_Alphabet[k_Triple & 0x3fU]);
        i += 3;
    }
    if (i < input.size())
    {
        const uint32_t k_B0 = static_cast<uint32_t>(static_cast<unsigned char>(input[i]));
        const bool k_HasB1 = (i + 1 < input.size());
        const uint32_t k_B1 = k_HasB1 ? static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1])) : 0U;
        const uint32_t k_Triple = (k_B0 << 16U) | (k_B1 << 8U);
        out.push_back(k_Alphabet[(k_Triple >> 18U) & 0x3fU]);
        out.push_back(k_Alphabet[(k_Triple >> 12U) & 0x3fU]);
        out.push_back(k_HasB1 ? k_Alphabet[(k_Triple >> 6U) & 0x3fU] : '=');
        out.push_back('=');
    }
    return out;
}

auto EnvFlagEnabled(const char* suffix) -> bool
{
    if (const auto k_Value = TryAgniEnv(suffix); k_Value && *k_Value)
    {
        return **k_Value == "1" || AsciiLower(**k_Value) == "true";
    }
    return false;
}

struct HttpsOrigin
{
    std::string m_Origin;
    std::string m_Host;
    std::string m_Port;
};

auto ParseHttpsOrigin(std::string_view url) -> std::optional<HttpsOrigin>
{
    constexpr std::string_view k_Scheme = "https://";
    if (!StartsWithIgnoreCase(url, k_Scheme))
    {
        return std::nullopt;
    }
    const auto k_Rest = url.substr(k_Scheme.size());
    const auto k_EndAuth = k_Rest.find_first_of("/?#");
    const auto k_Authority = (k_EndAuth == std::string_view::npos) ? k_Rest : k_Rest.substr(0, k_EndAuth);
    const auto k_At = k_Authority.rfind('@');
    const auto k_HostPort = (k_At == std::string_view::npos) ? k_Authority : k_Authority.substr(k_At + 1);
    if (k_HostPort.empty() || HasControlChar(k_HostPort))
    {
        return std::nullopt;
    }
    std::string_view host;
    std::string_view port;
    if (k_HostPort.front() == '[')
    {
        const auto k_Close = k_HostPort.find(']');
        if (k_Close == std::string_view::npos || k_Close <= 1)
        {
            return std::nullopt;
        }
        host = k_HostPort.substr(0, k_Close + 1);
        const auto k_Tail = k_HostPort.substr(k_Close + 1);
        if (!k_Tail.empty())
        {
            if (k_Tail.front() != ':')
            {
                return std::nullopt;
            }
            port = k_Tail.substr(1);
        }
    }
    else
    {
        const auto k_Colon = k_HostPort.find(':');
        if (k_Colon != std::string_view::npos)
        {
            if (k_HostPort.find(':', k_Colon + 1) != std::string_view::npos)
            {
                return std::nullopt;
            }
            host = k_HostPort.substr(0, k_Colon);
            port = k_HostPort.substr(k_Colon + 1);
        }
        else
        {
            host = k_HostPort;
        }
    }
    if (host.empty() || host.find('\\') != std::string_view::npos || host.find('"') != std::string_view::npos ||
        host.find(' ') != std::string_view::npos)
    {
        return std::nullopt;
    }
    if (!port.empty())
    {
        if (!IsDigits(port) || port.size() > 5 || port.front() == '0')
        {
            return std::nullopt;
        }
        unsigned portNum = 0;
        for (const char k_C : port)
        {
            portNum = portNum * 10 + static_cast<unsigned>(k_C - '0');
        }
        if (portNum == 0 || portNum > 65535)
        {
            return std::nullopt;
        }
    }
    const std::string k_LowerHost = AsciiLower(host);
    std::string origin = "https://" + k_LowerHost;
    if (!port.empty() && port != "443")
    {
        origin.push_back(':');
        origin.append(port);
    }
    origin.push_back('/');
    return HttpsOrigin{std::move(origin), k_LowerHost, std::string(port)};
}

auto IsGitHubOrigin(const HttpsOrigin& origin) -> bool
{
    return origin.m_Host == "github.com" && (origin.m_Port.empty() || origin.m_Port == "443");
}

auto TargetRemoteUrl(const std::vector<std::string>& arguments) -> std::optional<std::string_view>
{
    if (arguments.empty())
    {
        return std::nullopt;
    }
    const std::string_view k_Subcommand = arguments[0];
    if (k_Subcommand != "fetch" && k_Subcommand != "ls-remote")
    {
        return std::nullopt;
    }
    for (size_t i = 1; i + 1 < arguments.size(); ++i)
    {
        if (arguments[i] == "--")
        {
            return std::string_view(arguments[i + 1]);
        }
    }
    return std::nullopt;
}

struct GitConfigEntry
{
    std::string m_Section;
    std::string m_Subsection;
    std::string m_Key;
    std::string m_Value;
};

struct SafeUserGitConfig
{
    std::vector<GitConfigEntry> m_Credentials;
    std::vector<GitConfigEntry> m_Http;
    std::vector<GitConfigEntry> m_InsteadOf;
};

auto AppendConfigEntry(std::string& out, const GitConfigEntry& entry) -> void
{
    out.push_back('[');
    out.append(entry.m_Section);
    if (!entry.m_Subsection.empty())
    {
        out.append(" \"");
        out.append(EscapeGitConfigString(entry.m_Subsection));
        out.push_back('"');
    }
    out.append("]\n\t");
    out.append(entry.m_Key);
    out.append(" = \"");
    out.append(EscapeGitConfigString(entry.m_Value));
    out.append("\"\n");
}

auto IsAllowedCredentialKey(std::string_view key, bool hasValue) -> bool
{
    if (key == "helper")
    {
        return true;
    }
    if (key == "username")
    {
        return hasValue;
    }
    if (key == "usehttppath")
    {
        return true;
    }
    return false;
}

void ParseSafeUserGitConfigOutput(std::string_view data, SafeUserGitConfig& parsed)
{
    for (size_t pos = 0; pos < data.size();)
    {
        const auto k_Nul = data.find('\0', pos);
        const auto k_End = (k_Nul == std::string_view::npos) ? data.size() : k_Nul;
        const auto k_Record = data.substr(pos, k_End - pos);
        pos = (k_Nul == std::string_view::npos) ? data.size() : k_Nul + 1;
        if (k_Record.empty())
        {
            continue;
        }
        const auto k_Nl = k_Record.find('\n');
        const std::string_view k_Key = (k_Nl == std::string_view::npos) ? k_Record : k_Record.substr(0, k_Nl);
        std::string_view value = (k_Nl == std::string_view::npos) ? std::string_view{} : k_Record.substr(k_Nl + 1);
        const bool k_HasSeparator = (k_Nl != std::string_view::npos);
        if (k_Key.empty() || HasControlChar(k_Key) || HasControlChar(value))
        {
            continue;
        }
        if (k_Key == "http.sslbackend" || k_Key == "http.sslcainfo" || k_Key == "http.proxy")
        {
            if (!value.empty())
            {
                parsed.m_Http.push_back({"http", {}, std::string(k_Key.substr(5)), std::string(value)});
            }
            continue;
        }
        if (k_Key.starts_with("credential."))
        {
            const auto k_Rest = k_Key.substr(11);
            const auto k_LastDot = k_Rest.rfind('.');
            if (k_LastDot == std::string_view::npos)
            {
                if (!k_HasSeparator && k_Rest == "usehttppath")
                {
                    value = "true";
                }
                if (IsAllowedCredentialKey(k_Rest, !value.empty()) && (k_Rest != "usehttppath" || !value.empty()))
                {
                    parsed.m_Credentials.push_back({"credential", {}, std::string(k_Rest), std::string(value)});
                }
            }
            else
            {
                const auto k_Scope = k_Rest.substr(0, k_LastDot);
                const auto k_SubKey = k_Rest.substr(k_LastDot + 1);
                if (!StartsWithIgnoreCase(k_Scope, "https://"))
                {
                    continue;
                }
                if (!k_HasSeparator && k_SubKey == "usehttppath")
                {
                    value = "true";
                }
                if (IsAllowedCredentialKey(k_SubKey, !value.empty()) && (k_SubKey != "usehttppath" || !value.empty()))
                {
                    parsed.m_Credentials.push_back(
                        {"credential", std::string(k_Scope), std::string(k_SubKey), std::string(value)});
                }
            }
            continue;
        }
        constexpr std::string_view k_UrlPrefix = "url.";
        constexpr std::string_view k_InsteadOfSuffix = ".insteadof";
        if (k_Key.starts_with(k_UrlPrefix) && EndsWithIgnoreCase(k_Key, k_InsteadOfSuffix) &&
            k_Key.size() > k_UrlPrefix.size() + k_InsteadOfSuffix.size())
        {
            const auto k_Base =
                k_Key.substr(k_UrlPrefix.size(), k_Key.size() - k_UrlPrefix.size() - k_InsteadOfSuffix.size());
            if (!value.empty() &&
                (StartsWithIgnoreCase(k_Base, "https://") || StartsWithIgnoreCase(k_Base, "ssh://")) &&
                !StartsWithIgnoreCase(value, "file://"))
            {
                parsed.m_InsteadOf.push_back({"url", std::string(k_Base), "insteadOf", std::string(value)});
            }
        }
    }
}

auto ReadSafeUserGitConfig(const std::string& program) -> SafeUserGitConfig
{
    static std::mutex cacheMutex;
    static std::map<std::string, SafeUserGitConfig> cache;
    {
        const std::lock_guard<std::mutex> k_Lock(cacheMutex);
        if (const auto k_Found = cache.find(program); k_Found != cache.end())
        {
            return k_Found->second;
        }
    }
    SafeUserGitConfig parsed;
    bool anySpawned = false;
    const std::vector<std::pair<std::string, std::string>> k_Env = {{"GIT_TERMINAL_PROMPT", "0"}};
    // Query ONLY --system then --global; NEVER bare `config --list` (which reads untrusted local .git/config).
    for (const char* scope : {"--system", "--global"})
    {
        const auto k_Output = TryCaptureProcess({program, "config", scope, "--list", "--null"}, k_GitLsRemoteLimit,
                                                false, k_GitTimeoutMs, nullptr, &GitLocationVariables(), &k_Env);
        if (!k_Output)
        {
            continue;
        }
        anySpawned = true;
        if (k_Output->m_ExitCode == 0 && !k_Output->m_Truncated)
        {
            ParseSafeUserGitConfigOutput(k_Output->m_Out, parsed);
        }
    }
    if (!anySpawned)
    {
        return parsed;
    }
    const std::lock_guard<std::mutex> k_Lock(cacheMutex);
    const auto [k_It, k_Inserted] = cache.emplace(program, std::move(parsed));
    (void)k_Inserted;
    return k_It->second;
}

auto WritePrivateConfigFile(const Fs::path& path, std::string_view contents) -> std::expected<void, Error>
{
#ifndef _WIN32
    const int k_OpenFlags = static_cast<int>(static_cast<unsigned>(O_WRONLY) | static_cast<unsigned>(O_CREAT) |
                                             static_cast<unsigned>(O_TRUNC) | static_cast<unsigned>(O_NOFOLLOW));
    const mode_t k_Mode = static_cast<mode_t>(static_cast<unsigned>(S_IRUSR) | static_cast<unsigned>(S_IWUSR));
    const int k_Fd = ::open(path.c_str(), k_OpenFlags, k_Mode);
    if (k_Fd < 0)
    {
        return GitError("PKG0002", "cannot create temporary git config file");
    }
    size_t written = 0;
    while (written < contents.size())
    {
        const ssize_t k_N = ::write(k_Fd, contents.data() + written, contents.size() - written);
        if (k_N < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            ::close(k_Fd);
            std::error_code ignored;
            Fs::remove(path, ignored);
            return GitError("PKG0002", "cannot write temporary git config file");
        }
        written += static_cast<size_t>(k_N);
    }
    if (::close(k_Fd) != 0)
    {
        std::error_code ignored;
        Fs::remove(path, ignored);
        return GitError("PKG0002", "cannot close temporary git config file");
    }
#else
    std::ofstream out(path, static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                            static_cast<unsigned>(std::ios::trunc)));
    if (!out)
    {
        return GitError("PKG0002", "cannot create temporary git config file");
    }
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    out.flush();
    if (!out)
    {
        out.close();
        std::error_code ignored;
        Fs::remove(path, ignored);
        return GitError("PKG0002", "cannot write temporary git config file");
    }
#endif
    return {};
}

struct ScopedConfigFile
{
    Fs::path m_Path;
    bool m_Active = false;
    ScopedConfigFile(Fs::path path, bool active) : m_Path(std::move(path)), m_Active(active)
    {
    }
    ScopedConfigFile(const ScopedConfigFile&) = delete;
    auto operator=(const ScopedConfigFile&) -> ScopedConfigFile& = delete;
    ~ScopedConfigFile()
    {
        if (m_Active && !m_Path.empty())
        {
            std::error_code ignored;
            Fs::remove(m_Path, ignored);
        }
    }
};

auto AppendBasicAuthHeader(std::string& config, const std::string& origin, std::string_view username,
                           std::string_view token, const char* sourceName) -> std::expected<void, Error>
{
    if (HasControlChar(token) || HasControlChar(username) || username.find(':') != std::string_view::npos)
    {
        return GitError("PKG0002", std::string(sourceName) + " contains invalid control characters or ':'");
    }
    std::string credentials;
    credentials.reserve(username.size() + 1 + token.size());
    credentials.append(username);
    credentials.push_back(':');
    credentials.append(token);
    const std::string k_HeaderValue = "Authorization: Basic " + Base64Encode(credentials);
    AppendConfigEntry(config, {"http", origin, "extraHeader", k_HeaderValue});
    return {};
}

auto BuildRemoteGitConfig(const std::string& program, std::string_view url) -> std::expected<std::string, Error>
{
    if (StartsWithIgnoreCase(url, "file://"))
    {
        return std::string{};
    }
    const auto k_Origin = ParseHttpsOrigin(url);
    std::string config;
    bool tier1Matched = false;
    if (k_Origin)
    {
        if (const auto k_ExplicitToken = TryAgniEnv("GIT_TOKEN");
            k_ExplicitToken && *k_ExplicitToken && !(*k_ExplicitToken)->empty())
        {
            std::string username = "x-access-token";
            if (const auto k_ExplicitUser = TryAgniEnv("GIT_USERNAME");
                k_ExplicitUser && *k_ExplicitUser && !(*k_ExplicitUser)->empty())
            {
                username = **k_ExplicitUser;
            }
            if (auto ok = AppendBasicAuthHeader(config, k_Origin->m_Origin, username, **k_ExplicitToken,
                                                "AGNI_GIT_TOKEN/AGNI_GIT_USERNAME");
                !ok)
            {
                return std::unexpected(ok.error());
            }
            tier1Matched = true;
        }
        else if (IsGitHubOrigin(*k_Origin))
        {
            const char* tokenSource = nullptr;
            std::optional<std::string> token;
            if (const auto k_Gh = TryEnvironmentValue("GITHUB_TOKEN"); k_Gh && *k_Gh && !(*k_Gh)->empty())
            {
                token = **k_Gh;
                tokenSource = "GITHUB_TOKEN";
            }
            else if (const auto k_Cli = TryEnvironmentValue("GH_TOKEN"); k_Cli && *k_Cli && !(*k_Cli)->empty())
            {
                token = **k_Cli;
                tokenSource = "GH_TOKEN";
            }
            if (token && tokenSource != nullptr)
            {
                if (auto ok = AppendBasicAuthHeader(config, k_Origin->m_Origin, "x-access-token", *token, tokenSource);
                    !ok)
                {
                    return std::unexpected(ok.error());
                }
                tier1Matched = true;
            }
        }
    }
    const bool k_UseInsteadOf = EnvFlagEnabled("GIT_USE_INSTEAD_OF") || EnvFlagEnabled("GIT_USE_USER_CONFIG");
    if (k_Origin || k_UseInsteadOf)
    {
        const auto& userConfig = ReadSafeUserGitConfig(program);
        if (k_Origin)
        {
            if (!tier1Matched)
            {
                for (const auto& entry : userConfig.m_Credentials)
                {
                    AppendConfigEntry(config, entry);
                }
            }
            for (const auto& entry : userConfig.m_Http)
            {
                AppendConfigEntry(config, entry);
            }
        }
        if (k_UseInsteadOf)
        {
            for (const auto& entry : userConfig.m_InsteadOf)
            {
                AppendConfigEntry(config, entry);
            }
        }
    }
    return config;
}

auto IsGitAuthFailure(std::string_view err) -> bool
{
    return err.find("could not read Username") != std::string_view::npos ||
           err.find("Authentication failed") != std::string_view::npos ||
           err.find("terminal prompts disabled") != std::string_view::npos;
}

} // namespace

// `git version 2.45.1.windows.1` -> {2, 45}; nullopt when the text has no such prefix.
auto ParseGitVersion(std::string_view text) -> std::optional<std::pair<unsigned, unsigned>>
{
    constexpr std::string_view k_Prefix = "git version ";
    if (!text.starts_with(k_Prefix))
    {
        return std::nullopt;
    }
    text.remove_prefix(k_Prefix.size());
    const auto k_Number = [&]() -> std::optional<unsigned>
    {
        unsigned value = 0;
        size_t digits = 0;
        while (digits < text.size() && digits < 6 && text[digits] >= '0' && text[digits] <= '9')
        {
            value = value * 10 + static_cast<unsigned>(text[digits] - '0');
            ++digits;
        }
        text.remove_prefix(digits);
        return digits == 0 ? std::nullopt : std::optional<unsigned>(value);
    };
    const auto k_Major = k_Number();
    if (!k_Major || text.empty() || text.front() != '.')
    {
        return std::nullopt;
    }
    text.remove_prefix(1);
    const auto k_Minor = k_Number();
    if (!k_Minor)
    {
        return std::nullopt;
    }
    return std::pair{*k_Major, *k_Minor};
}

// GIT_CONFIG_GLOBAL (the clean-config rule above) needs git 2.32: an older git ignores it and
// reads the user's global config file, so fetching with one is refused, never silently unclean.
// Checked once per program per process.
auto RequireCleanConfigGit(const Scratch& where) -> std::expected<void, Error>
{
    static std::map<std::string, bool> checked;
    const auto k_Program = GitProgram();
    if (!k_Program)
    {
        return std::unexpected(k_Program.error());
    }
    if (checked.contains(*k_Program))
    {
        return {};
    }
    const auto k_Configuration = GitCleanConfiguration(where);
    const auto k_Output = TryCaptureProcess({*k_Program, "--version"}, k_GitOutputLimit, false, k_GitTimeoutMs, nullptr,
                                            &GitLocationVariables(), &k_Configuration);
    if (!k_Output)
    {
        return GitError("PKG0002", "git could not run: " + k_Output.error());
    }
    const auto k_Version = ParseGitVersion(k_Output->m_Out);
    if (k_Output->m_ExitCode != 0 || !k_Version || *k_Version < std::pair<unsigned, unsigned>{2, 32})
    {
        return GitError("PKG0002", "git dependencies need git 2.32 or newer (an older git ignores "
                                   "GIT_CONFIG_GLOBAL and would read your global git config); found: " +
                                       Shown(k_Output->m_Out.substr(0, k_Output->m_Out.find('\n'))));
    }
    checked.emplace(*k_Program, true);
    return {};
}

auto RunGit(const Scratch& where, const std::vector<std::string>& arguments, bool allowFileProtocol, size_t outputLimit)
    -> std::expected<ProcessOutput, Error>
{
    const auto k_Program = GitProgram();
    if (!k_Program)
    {
        return std::unexpected(k_Program.error());
    }
    std::vector<std::string> command = {*k_Program,
                                        "--git-dir=" + where.m_Repository.string(),
                                        "--work-tree=" + where.m_Tree.string(),
                                        "-c",
                                        "core.hooksPath=" + where.m_Hooks.string(),
                                        "-c",
                                        "core.fsmonitor=false",
                                        "-c",
                                        "core.symlinks=false",
                                        "-c",
                                        "core.autocrlf=false",
                                        "-c",
                                        "core.eol=lf",
                                        "-c",
                                        "filter.lfs.smudge=",
                                        "-c",
                                        "filter.lfs.process=",
                                        "-c",
                                        "filter.lfs.required=false",
                                        "-c",
                                        "submodule.recurse=false",
                                        "-c",
                                        "transfer.fsckObjects=true",
                                        "-c",
                                        "protocol.allow=never",
                                        "-c",
                                        "protocol.https.allow=always",
                                        "-c",
                                        "protocol.ssh.allow=always",
                                        "-c",
                                        allowFileProtocol ? "protocol.file.allow=always" : "protocol.file.allow=never",
                                        "-c",
                                        "advice.detachedHead=false",
                                        "-c",
                                        "init.defaultBranch=main"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    ScopedConfigFile configGuard{where.m_Config, false};
    if (const auto k_RemoteUrl = TargetRemoteUrl(arguments))
    {
        const auto k_ConfigText = BuildRemoteGitConfig(*k_Program, *k_RemoteUrl);
        if (!k_ConfigText)
        {
            return std::unexpected(k_ConfigText.error());
        }
        if (!k_ConfigText->empty())
        {
            configGuard.m_Active = true;
            if (auto ok = WritePrivateConfigFile(where.m_Config, *k_ConfigText); !ok)
            {
                return std::unexpected(ok.error());
            }
        }
    }
    const auto k_Configuration = GitCleanConfiguration(where);
    auto output = TryCaptureProcess(command, outputLimit, false, k_GitTimeoutMs, nullptr, &GitLocationVariables(),
                                    &k_Configuration);
    if (!output)
    {
        return GitError("PKG0002", "git could not run: " + output.error());
    }
    if (output->m_ExitCode != 0 && IsGitAuthFailure(output->m_Err))
    {
        constexpr std::string_view k_Hint =
            "\nhint: configure a git credential helper, set AGNI_GIT_TOKEN or GITHUB_TOKEN, "
            "or set AGNI_GIT_USE_INSTEAD_OF=1 for SSH insteadOf rewrites";
        if (!output->m_Err.empty() && output->m_Err.back() == '\n')
        {
            output->m_Err.pop_back();
        }
        output->m_Err.append(k_Hint);
    }
    return std::move(*output);
}

void RemoveTree(const Fs::path& path) noexcept
{
    // Git writes its object files read-only; clear that so removal works on Windows too.
    std::error_code error;
    for (auto it = Fs::recursive_directory_iterator(path, error); !error && it != Fs::recursive_directory_iterator();
         it.increment(error))
    {
        std::error_code ignored;
        if (!it->is_symlink(ignored))
        {
            Fs::permissions(it->path(), Fs::perms::owner_write, Fs::perm_options::add, ignored);
        }
    }
    Fs::remove_all(path, error);
}

ScratchDir::~ScratchDir()
{
    if (!m_Path.empty())
    {
        RemoveTree(m_Path);
        m_Path.clear();
    }
}

auto TemporarySuffix() -> std::string
{
    std::random_device device;
    std::uniform_int_distribution<uint64_t> pick;
    return HashHex(std::to_string(pick(device)) + std::to_string(pick(device))).substr(0, 16);
}

auto CacheKey(const std::string& url, const std::string& rev) -> std::string
{
    return HashHex(url + '\n' + rev).substr(0, 32);
}

auto CheckSource(const std::string& url, const std::string& rev) -> std::expected<void, Error>
{
    if (!ValidGitUrl(url))
    {
        return GitError("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                                   "at most " +
                                       std::to_string(k_MaxGitUrl) +
                                       " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!ValidGitRev(rev))
    {
        return GitError("PKG0001", "git dependency rev must be a full 40- or 64-digit lower-case commit hash "
                                   "(branches and tags are not pinned content)");
    }
    return {};
}

// A discard renames the checkout to `<key>.old-<suffix>` and then removes it; a process killed
// between the two leaves that directory. The first cache open of a process removes such
// leftovers (never `.tmp-` scratch: that may be another process's fetch in flight).
auto OpenGitCache() -> std::expected<Fs::path, Error>
{
    static bool swept = false;
    auto cache = TryGitCacheRoot();
    if (!cache)
    {
        return cache;
    }
    if (swept)
    {
        return cache;
    }
    swept = true;
    std::error_code error;
    std::vector<Fs::path> leftovers;
    for (auto it = Fs::directory_iterator(*cache, error); !error && it != Fs::directory_iterator(); it.increment(error))
    {
        const auto k_Name = it->path().filename().string();
        const auto k_Dot = k_Name.find(".old-");
        std::error_code ignored;
        if (k_Dot == 32 && LowerHex(std::string_view(k_Name).substr(0, 32)) && it->is_directory(ignored) &&
            !it->is_symlink(ignored))
        {
            leftovers.push_back(it->path());
        }
    }
    for (const auto& path : leftovers)
    {
        RemoveTree(path);
    }
    return cache;
}

auto CreateGitScratch(const Fs::path& cache, const std::string& prefix, bool allowFileProtocol)
    -> std::expected<Scratch, Error>
{
    std::error_code error;
    Fs::create_directories(cache, error);
    const auto k_ScratchRoot = cache / (prefix + TemporarySuffix());
    Scratch where{k_ScratchRoot / "no-hooks", k_ScratchRoot / "repo.git", k_ScratchRoot / "tree",
                  k_ScratchRoot / "no-config"};
    ScratchDir cleanup{k_ScratchRoot};
    Fs::create_directories(where.m_Tree, error);
    if (error)
    {
        return GitError("PKG0002", "cannot create the git scratch directory " + where.m_Tree.string());
    }
    if (auto ok = RequireCleanConfigGit(where); !ok)
    {
        return std::unexpected(ok.error());
    }
    auto init = RunGit(where, {"init", "-q"}, allowFileProtocol);
    if (!init)
    {
        return std::unexpected(init.error());
    }
    if (init->m_ExitCode != 0)
    {
        return GitError("PKG0002", "git dependency init failed (exit " + std::to_string(init->m_ExitCode) +
                                       "): " + Shown(init->m_Err));
    }
    cleanup.Release();
    return where;
}

auto CheckFetchAllowed(const std::string& url, GitFetch fetch) -> std::expected<void, Error>
{
    if (!ValidGitUrl(url))
    {
        return GitError("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                                   "at most " +
                                       std::to_string(k_MaxGitUrl) +
                                       " bytes without spaces, '\\', brackets, or control characters");
    }
    if (fetch == GitFetch::Offline)
    {
        return GitError("PKG0002", "git dependency is not in the cache and --offline forbids fetching: " + url);
    }
    if (fetch == GitFetch::Unprepared)
    {
        return GitError("PKG0007", "dependencies are not prepared; run " + std::string(k_ToolName) +
                                       " fetch explicitly before checking");
    }
    return {};
}

auto ParseLsRemoteLines(std::string_view out) -> std::vector<std::pair<std::string, std::string>>
{
    std::vector<std::pair<std::string, std::string>> entries;
    for (size_t pos = 0; pos < out.size();)
    {
        auto nl = out.find('\n', pos);
        if (nl == std::string_view::npos)
        {
            nl = out.size();
        }
        auto line = out.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
        {
            line.remove_suffix(1);
        }
        pos = nl + 1;
        if (line.empty())
        {
            continue;
        }
        const auto k_Tab = line.find('\t');
        if (k_Tab == std::string_view::npos)
        {
            continue;
        }
        const auto k_Oid = line.substr(0, k_Tab);
        const auto k_Ref = line.substr(k_Tab + 1);
        if (!ValidGitRev(k_Oid) || k_Ref.empty())
        {
            continue;
        }
        entries.emplace_back(std::string(k_Oid), std::string(k_Ref));
    }
    return entries;
}

} // namespace GitInternal

namespace Fs = std::filesystem;

auto TryGitCacheRoot() -> std::expected<Fs::path, Error>
{
    if (const auto k_Home = GitInternal::AbsoluteAgniEnvPath("HOME"))
    {
        return *k_Home / "git";
    }
#ifdef _WIN32
    if (const auto k_Local = GitInternal::AbsoluteEnvironment("LOCALAPPDATA"))
    {
        return *k_Local / "agni" / "git";
    }
#else
    if (const auto k_Xdg = GitInternal::AbsoluteEnvironment("XDG_CACHE_HOME"))
    {
        return *k_Xdg / "agni" / "git";
    }
    if (const auto k_Home = GitInternal::AbsoluteEnvironment("HOME"))
    {
        return *k_Home / ".cache" / "agni" / "git";
    }
#endif
    return GitInternal::GitError("PKG0002",
                                 "cannot locate the git dependency cache; set AGNI_HOME to an absolute path");
}

auto TryTreeChecksum(const Fs::path& root) -> std::expected<std::string, Error>
{
    std::vector<std::pair<std::string, Fs::path>> files;
    std::error_code error;
    for (auto it = Fs::recursive_directory_iterator(root, error); !error && it != Fs::recursive_directory_iterator();
         it.increment(error))
    {
        const auto k_Status = it->symlink_status(error);
        if (error)
        {
            break;
        }
        // A link or junction could point outside the checkout; git with core.symlinks=false
        // writes none, so one here means the cache was tampered with.
        if (Fs::is_symlink(k_Status) || (!Fs::is_regular_file(k_Status) && !Fs::is_directory(k_Status)))
        {
            return GitInternal::GitError("PKG0007",
                                         "git dependency checkout holds a link or special file: " +
                                             GitInternal::Shown(it->path().lexically_relative(root).generic_string()));
        }
        if (Fs::is_regular_file(k_Status))
        {
            files.emplace_back(it->path().lexically_relative(root).generic_string(), it->path());
        }
    }
    if (error)
    {
        return GitInternal::GitError("PKG0007", "cannot read the git dependency checkout " + root.string());
    }
    std::sort(files.begin(), files.end());
    Hasher hasher;
    hasher.Update("agni-git-tree-1\n");
    std::vector<char> buffer(size_t{1} << 16U);
    for (const auto& [k_Name, k_Path] : files)
    {
        std::ifstream input(k_Path, std::ios::binary);
        if (!input)
        {
            return GitInternal::GitError("PKG0007",
                                         "cannot read the git dependency file " + GitInternal::Shown(k_Name));
        }
        const auto k_Size = Fs::file_size(k_Path, error);
        if (error)
        {
            return GitInternal::GitError("PKG0007",
                                         "cannot read the git dependency file " + GitInternal::Shown(k_Name));
        }
        hasher.Update(k_Name).Update("\0", 1).Update(std::to_string(k_Size)).Update("\0", 1);
        uint64_t seen = 0;
        while (input)
        {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto k_Got = static_cast<size_t>(input.gcount());
            seen += k_Got;
            hasher.Update(buffer.data(), k_Got);
        }
        if (seen != k_Size)
        {
            return GitInternal::GitError("PKG0007", "git dependency file changed while it was read: " +
                                                        GitInternal::Shown(k_Name));
        }
    }
    return hasher.GetHexDigest();
}

} // namespace Agni::Project
