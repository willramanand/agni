#pragma once

#include "GitSource.hpp"
#include "package/Error.hpp"
#include "platform/Subprocess.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Project::GitInternal
{

namespace Fs = std::filesystem;

[[nodiscard]]
inline auto GitError(const std::string& code, const std::string& message) -> std::unexpected<Error>
{
    return std::unexpected<Error>(Error(code, message));
}

inline constexpr size_t k_MaxGitUrl = 2048;
inline constexpr size_t k_MaxGitSelectorBytes = 256;
// Bounded child output (diagnostics excerpt it) and a deadline per git step (a hung server).
inline constexpr size_t k_GitOutputLimit = size_t{64} * 1024;
inline constexpr size_t k_GitLsRemoteLimit = size_t{4} * 1024 * 1024;
inline constexpr unsigned k_GitTimeoutMs = 10 * 60 * 1000;

auto Shown(std::string_view text) -> std::string;
auto LowerHex(std::string_view text) -> bool;
auto IsDigits(std::string_view s) -> bool;
auto Registry() -> std::map<Fs::path, GitSource>&;
auto AbsoluteEnvironment(const char* name) -> std::optional<Fs::path>;
auto AbsoluteAgniEnvPath(const char* suffix) -> std::optional<Fs::path>;
[[nodiscard]]
auto GitProgram() -> std::expected<std::string, Error>;

// Every git call: no hooks, no fsmonitor, no symlinks, no end-of-line or LFS rewriting (the
// checksum must not depend on the host), no submodules, fsck on received objects, and only the
// https / ssh / file transports (never ext:: or other helpers).
// Where one fetch works. The repository and work tree are named on every call: a command-line
// flag beats the environment, so a GIT_DIR the user's shell (a pre-push hook, say) exported can
// never point these calls at the user's own repository.
struct Scratch
{
    Fs::path m_Hooks; // never created: no hook can exist
    Fs::path m_Repository, m_Tree;
    Fs::path m_Config; // child's isolated global config file (empty unless remote auth/http config is written)
};

struct ScratchDir
{
    Fs::path m_Path;
    ScratchDir(const ScratchDir&) = delete;
    auto operator=(const ScratchDir&) -> ScratchDir& = delete;
    explicit ScratchDir(Fs::path p) : m_Path(std::move(p))
    {
    }
    ~ScratchDir();
    void Release() noexcept
    {
        m_Path.clear();
    }
};

auto GitLocationVariables() -> const std::vector<std::string>&;
auto GitCleanConfiguration(const Scratch& where) -> std::vector<std::pair<std::string, std::string>>;
auto ParseGitVersion(std::string_view text) -> std::optional<std::pair<unsigned, unsigned>>;
[[nodiscard]]
auto RequireCleanConfigGit(const Scratch& where) -> std::expected<void, Error>;
[[nodiscard]]
auto RunGit(const Scratch& where, const std::vector<std::string>& arguments, bool allowFileProtocol = false,
            size_t outputLimit = k_GitOutputLimit) -> std::expected<ProcessOutput, Error>;
void RemoveTree(const Fs::path& path) noexcept;
auto TemporarySuffix() -> std::string;
auto CacheKey(const std::string& url, const std::string& rev) -> std::string;
[[nodiscard]]
auto CheckSource(const std::string& url, const std::string& rev) -> std::expected<void, Error>;
[[nodiscard]]
auto OpenGitCache() -> std::expected<Fs::path, Error>;
[[nodiscard]]
auto CreateGitScratch(const Fs::path& cache, const std::string& prefix, bool allowFileProtocol = false)
    -> std::expected<Scratch, Error>;
[[nodiscard]]
auto CheckFetchAllowed(const std::string& url, GitFetch fetch) -> std::expected<void, Error>;
auto ParseLsRemoteLines(std::string_view out) -> std::vector<std::pair<std::string, std::string>>;

} // namespace Agni::Project::GitInternal
