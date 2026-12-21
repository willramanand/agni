#include "package/git/Internal.hpp"

#include "base/Hash.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"
#include "support/ToolName.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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
    constexpr char separator = ':';
    constexpr const char* name = "git";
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

// D-B18: git runs with a clean configuration. The system and the user's global config files are
// never read (no credential helper, `url.<base>.insteadOf` rewrite, hooks path, alias or filter
// from them), and git never prompts on the terminal (a private https repository fails instead of
// hanging; ssh keys / agents still work, they are not git config).
auto GitCleanConfiguration(const Scratch& where) -> std::vector<std::pair<std::string, std::string>>
{
    return {{"GIT_CONFIG_NOSYSTEM", "1"}, {"GIT_CONFIG_GLOBAL", where.m_Config.string()}, {"GIT_TERMINAL_PROMPT", "0"}};
}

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
    const auto k_Configuration = GitCleanConfiguration(where);
    auto output = TryCaptureProcess(command, outputLimit, false, k_GitTimeoutMs, nullptr, &GitLocationVariables(),
                                    &k_Configuration);
    if (!output)
    {
        return GitError("PKG0002", "git could not run: " + output.error());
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
    if (!valid_git_url(url))
    {
        return GitError("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                                   "at most " +
                                       std::to_string(k_MaxGitUrl) +
                                       " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!valid_git_rev(rev))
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
    auto cache = try_git_cache_root();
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
    const Scratch k_Where{k_ScratchRoot / "no-hooks", k_ScratchRoot / "repo.git", k_ScratchRoot / "tree",
                          k_ScratchRoot / "no-config"};
    ScratchDir cleanup{k_ScratchRoot};
    Fs::create_directories(k_Where.m_Tree, error);
    if (error)
    {
        return GitError("PKG0002", "cannot create the git scratch directory " + k_Where.m_Tree.string());
    }
    if (auto ok = RequireCleanConfigGit(k_Where); !ok)
    {
        return std::unexpected(ok.error());
    }
    auto init = RunGit(k_Where, {"init", "-q"}, allowFileProtocol);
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
    return k_Where;
}

auto CheckFetchAllowed(const std::string& url, GitFetch fetch) -> std::expected<void, Error>
{
    if (!valid_git_url(url))
    {
        return GitError("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                                   "at most " +
                                       std::to_string(k_MaxGitUrl) +
                                       " bytes without spaces, '\\', brackets, or control characters");
    }
    if (fetch == GitFetch::offline)
    {
        return GitError("PKG0002", "git dependency is not in the cache and --offline forbids fetching: " + url);
    }
    if (fetch == GitFetch::unprepared)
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
        if (!valid_git_rev(k_Oid) || k_Ref.empty())
        {
            continue;
        }
        entries.emplace_back(std::string(k_Oid), std::string(k_Ref));
    }
    return entries;
}

} // namespace GitInternal

namespace Fs = std::filesystem;

auto try_git_cache_root() -> std::expected<Fs::path, Error>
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
    if (const auto xdg = git_internal::absolute_environment("XDG_CACHE_HOME"))
    {
        return *xdg / "agni" / "git";
    }
    if (const auto home = git_internal::absolute_environment("HOME"))
    {
        return *home / ".cache" / "agni" / "git";
    }
#endif
    return GitInternal::GitError("PKG0002",
                                 "cannot locate the git dependency cache; set AGNI_HOME to an absolute path");
}

auto try_tree_checksum(const Fs::path& root) -> std::expected<std::string, Error>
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
    hasher.Update("crux-git-tree-1\n");
    std::vector<char> buffer(1 << 16);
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
