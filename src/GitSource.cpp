#include "GitSource.hpp"
#include "package/git/Internal.hpp"
#include "support/ToolName.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Agni::Project
{
namespace Fs = std::filesystem;
namespace
{

// Git checkouts are append-only. Insertion never invalidates a previously
// returned origin, and no thread may observe a partially inserted node.
struct Checkouts
{
    std::mutex m_Mutex;
    std::map<Fs::path, GitSource> m_Sources;
};
auto Registry() -> Checkouts&
{
    static Checkouts checkouts;
    return checkouts;
}

void RegisterCheckout(const Fs::path& path, GitSource source)
{
    auto& registry = Registry();
    const std::lock_guard k_Lock(registry.m_Mutex);
    registry.m_Sources.emplace(path, std::move(source));
}

using GitInternal::CacheKey;
using GitInternal::CheckFetchAllowed;
using GitInternal::CheckSource;
using GitInternal::CreateGitScratch;
using GitInternal::GitError;
using GitInternal::k_GitLsRemoteLimit;
using GitInternal::k_MaxGitUrl;
using GitInternal::OpenGitCache;
using GitInternal::ParseLsRemoteLines;
using GitInternal::RemoveTree;
using GitInternal::RequireCleanConfigGit;
using GitInternal::RunGit;
using GitInternal::Scratch;
using GitInternal::ScratchDir;
using GitInternal::Shown;
using GitInternal::TemporarySuffix;

// The fetch itself: init a work tree whose git directory sits beside it, fetch exactly `rev`
// (shallow first; a server that refuses a hash want gets a full fetch), verify the commit, check
// it out; the tree holds only the package's files (no `.git` link).
auto FetchInto(const Fs::path& scratch, const std::string& url, const std::string& rev) -> std::expected<void, Error>
{
    const Scratch k_Where{scratch / "no-hooks", scratch / "repo.git", scratch / "tree", scratch / "no-config"};
    const auto& tree = k_Where.m_Tree;
    const auto k_Failed = [&](const char* step, const ProcessOutput& output)
    {
        const auto k_Detail = Shown(output.m_Err);
        return GitError("PKG0002", std::string("git dependency ") + step + " failed (exit " +
                                       std::to_string(output.m_ExitCode) + "): " + k_Detail);
    };
    if (auto ok = RequireCleanConfigGit(k_Where); !ok)
    {
        return ok;
    }
    std::error_code made;
    Fs::create_directories(tree, made);
    if (made)
    {
        return GitError("PKG0002", "cannot create the git checkout directory " + tree.string());
    }
    const bool k_AllowFile = url.starts_with("file://");
    auto init = RunGit(k_Where, {"init", "-q"}, k_AllowFile);
    if (!init)
    {
        return std::unexpected(init.error());
    }
    if (init->m_ExitCode != 0)
    {
        return k_Failed("init", *init);
    }
    const auto k_InTree = [&](const std::vector<std::string>& arguments)
    {
        return RunGit(k_Where, arguments, k_AllowFile);
    };
    auto shallow = k_InTree({"fetch", "-q", "--depth", "1", "--no-tags", "--", url, rev});
    if (!shallow)
    {
        return std::unexpected(shallow.error());
    }
    if (shallow->m_ExitCode != 0)
    {
        auto full = k_InTree({"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"});
        if (!full)
        {
            return std::unexpected(full.error());
        }
        if (full->m_ExitCode != 0)
        {
            return k_Failed("fetch", *full);
        }
    }
    auto commit = k_InTree({"rev-parse", "--verify", "-q", rev + "^{commit}", "--"});
    if (!commit)
    {
        return std::unexpected(commit.error());
    }
    if (commit->m_ExitCode != 0 || !commit->m_Out.starts_with(rev))
    {
        return GitError("PKG0002", "git dependency rev is not a commit of that repository: " + rev);
    }
    auto checkout = k_InTree({"checkout", "-q", "--detach", rev, "--"});
    if (!checkout)
    {
        return std::unexpected(checkout.error());
    }
    if (checkout->m_ExitCode != 0)
    {
        return k_Failed("checkout", *checkout);
    }
    // The git directory sits beside the tree and no `.git` link is written into it.
    return {};
}

} // namespace

auto TryDiscardGitCheckout(const std::string& url, const std::string& rev) -> std::expected<void, Error>
{
    if (auto ok = CheckSource(url, rev); !ok)
    {
        return ok;
    }
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Directory = *k_Cache / CacheKey(url, rev);
    std::error_code error;
    if (!Fs::is_directory(k_Directory, error))
    {
        return {};
    }
    // Renamed aside first: a concurrent reader sees the old tree or none, never a partial one.
    const auto k_Aside = *k_Cache / (CacheKey(url, rev) + ".old-" + TemporarySuffix());
    Fs::rename(k_Directory, k_Aside, error);
    if (error)
    {
        return GitError("PKG0002", "cannot discard the cached git checkout " + k_Directory.string());
    }
    RemoveTree(k_Aside);
    return {};
}

auto TryGitCheckout(const std::string& url, const std::string& rev, GitFetch fetch) -> std::expected<Fs::path, Error>
{
    if (auto ok = CheckSource(url, rev); !ok)
    {
        return std::unexpected(ok.error());
    }
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Key = CacheKey(url, rev);
    auto directory = *k_Cache / k_Key;
    std::error_code error;
    if (!Fs::is_directory(directory, error))
    {
        if (fetch == GitFetch::Offline)
        {
            return GitError("PKG0002", "git dependency is not in the cache and --offline forbids fetching: " + url);
        }
        if (fetch == GitFetch::Unprepared)
        {
            return GitError("PKG0007", "dependencies are not prepared; run " + std::string(k_ToolName) +
                                           " fetch explicitly before checking");
        }
        Fs::create_directories(*k_Cache, error);
        const auto k_Scratch = *k_Cache / (k_Key + ".tmp-" + TemporarySuffix());
        Fs::create_directories(k_Scratch, error);
        if (error)
        {
            return GitError("PKG0002", "cannot create the git dependency cache " + k_Cache->string());
        }
        ScratchDir cleanup{k_Scratch};
        if (auto fetched = FetchInto(k_Scratch, url, rev); !fetched)
        {
            return std::unexpected(fetched.error());
        }
        Fs::rename(k_Scratch / "tree", directory, error);
        // Lost a race with another fetch of the same key: its tree is the same commit.
        if (error && !Fs::is_directory(directory, error))
        {
            return GitError("PKG0002", "cannot publish the git dependency checkout " + directory.string());
        }
    }
    auto resolved = Fs::canonical(directory, error);
    if (error)
    {
        return GitError("PKG0002", "cannot resolve the git dependency checkout " + directory.string());
    }
    directory = std::move(resolved);
    if (GitOrigin(directory))
    {
        return directory;
    }
    auto sum = TryTreeChecksum(directory);
    if (!sum)
    {
        return std::unexpected(sum.error());
    }
    RegisterCheckout(directory, GitSource{url, rev, std::move(*sum)});
    return directory;
}

auto TryGitResolveTag(const std::string& url, const std::string& tag, GitFetch fetch)
    -> std::expected<std::string, Error>
{
    if (!ValidGitRef(tag))
    {
        return GitError("PKG0001", "git dependency tag must be 1..256 bytes of safe printable ASCII "
                                   "without spaces, '..', or leading '-'");
    }
    if (auto ok = CheckFetchAllowed(url, fetch); !ok)
    {
        return std::unexpected(ok.error());
    }
    const bool k_AllowFile = url.starts_with("file://");
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Where = CreateGitScratch(*k_Cache, "ls-", k_AllowFile);
    if (!k_Where)
    {
        return std::unexpected(k_Where.error());
    }
    const ScratchDir k_Cleanup{k_Where->m_Repository.parent_path()};
    const std::string k_Ref = "refs/tags/" + tag;
    const auto k_Out = RunGit(*k_Where, {"ls-remote", "--tags", "--", url, k_Ref, k_Ref + "^{}"},
                              url.starts_with("file://"), k_GitLsRemoteLimit);
    if (!k_Out)
    {
        return std::unexpected(k_Out.error());
    }
    if (k_Out->m_ExitCode != 0 || k_Out->m_Truncated)
    {
        return GitError("PKG0002", "git ls-remote failed for " + url + ": " + Shown(k_Out->m_Err));
    }
    std::string direct;
    std::string peeled;
    for (const auto& [k_Oid, k_LineRef] : ParseLsRemoteLines(k_Out->m_Out))
    {
        if (k_LineRef == k_Ref + "^{}")
        {
            peeled = k_Oid;
        }
        else if (k_LineRef == k_Ref)
        {
            direct = k_Oid;
        }
    }
    const std::string& chosen = !peeled.empty() ? peeled : direct;
    if (chosen.empty())
    {
        return GitError("PKG0002", "git tag '" + tag + "' not found in " + url);
    }
    return chosen;
}

auto TryGitResolveBranch(const std::string& url, const std::string& branch, GitFetch fetch)
    -> std::expected<std::string, Error>
{
    if (!ValidGitRef(branch))
    {
        return GitError("PKG0001", "git dependency branch must be 1..256 bytes of safe printable ASCII "
                                   "without spaces, '..', or leading '-'");
    }
    if (auto ok = CheckFetchAllowed(url, fetch); !ok)
    {
        return std::unexpected(ok.error());
    }
    const bool k_AllowFile = url.starts_with("file://");
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Where = CreateGitScratch(*k_Cache, "ls-", k_AllowFile);
    if (!k_Where)
    {
        return std::unexpected(k_Where.error());
    }
    const ScratchDir k_Cleanup{k_Where->m_Repository.parent_path()};
    const std::string k_Ref = "refs/heads/" + branch;
    const auto k_Out =
        RunGit(*k_Where, {"ls-remote", "--heads", "--", url, k_Ref}, url.starts_with("file://"), k_GitLsRemoteLimit);
    if (!k_Out)
    {
        return std::unexpected(k_Out.error());
    }
    if (k_Out->m_ExitCode != 0 || k_Out->m_Truncated)
    {
        return GitError("PKG0002", "git ls-remote failed for " + url + ": " + Shown(k_Out->m_Err));
    }
    for (const auto& [k_Oid, k_LineRef] : ParseLsRemoteLines(k_Out->m_Out))
    {
        if (k_LineRef == k_Ref)
        {
            return k_Oid;
        }
    }
    return GitError("PKG0002", "git branch '" + branch + "' not found in " + url);
}

auto TryGitListTags(const std::string& url, GitFetch fetch) -> std::expected<std::vector<GitTagRef>, Error>
{
    if (auto ok = CheckFetchAllowed(url, fetch); !ok)
    {
        return std::unexpected(ok.error());
    }
    const bool k_AllowFile = url.starts_with("file://");
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Where = CreateGitScratch(*k_Cache, "ls-", k_AllowFile);
    if (!k_Where)
    {
        return std::unexpected(k_Where.error());
    }
    const ScratchDir k_Cleanup{k_Where->m_Repository.parent_path()};
    const auto k_Out =
        RunGit(*k_Where, {"ls-remote", "--tags", "--", url}, url.starts_with("file://"), k_GitLsRemoteLimit);
    if (!k_Out)
    {
        return std::unexpected(k_Out.error());
    }
    if (k_Out->m_ExitCode != 0 || k_Out->m_Truncated)
    {
        return GitError("PKG0002", "git ls-remote failed for " + url + ": " + Shown(k_Out->m_Err));
    }
    std::map<std::string, std::pair<std::string, std::string>> byTag;
    constexpr std::string_view k_Prefix = "refs/tags/";
    for (const auto& [k_Oid, k_LineRef] : ParseLsRemoteLines(k_Out->m_Out))
    {
        if (!k_LineRef.starts_with(k_Prefix))
        {
            continue;
        }
        auto name = k_LineRef.substr(k_Prefix.size());
        const bool k_IsPeeled = name.ends_with("^{}");
        if (k_IsPeeled)
        {
            name.resize(name.size() - 3);
        }
        if (!ValidGitRef(name))
        {
            continue;
        }
        auto& slot = byTag[name];
        if (k_IsPeeled)
        {
            slot.second = k_Oid;
        }
        else
        {
            slot.first = k_Oid;
        }
    }
    std::vector<GitTagRef> result;
    result.reserve(byTag.size());
    for (auto& [k_Tag, oids] : byTag)
    {
        std::string chosen = !oids.second.empty() ? std::move(oids.second) : std::move(oids.first);
        if (!chosen.empty())
        {
            result.push_back({k_Tag, std::move(chosen)});
        }
    }
    return result;
}

auto TryGitResolveShortRev(const std::string& url, const std::string& revSpec, GitFetch fetch)
    -> std::expected<std::string, Error>
{
    if (!ValidGitUrl(url))
    {
        return GitError("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                                   "at most " +
                                       std::to_string(k_MaxGitUrl) +
                                       " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!ValidGitRevSpec(revSpec))
    {
        return GitError("PKG0001", "git dependency rev must be a 7- to 64-digit lower-case hex commit hash");
    }
    if (ValidGitRev(revSpec))
    {
        return revSpec;
    }
    if (auto ok = CheckFetchAllowed(url, fetch); !ok)
    {
        return std::unexpected(ok.error());
    }
    const bool k_AllowFile = url.starts_with("file://");
    const auto k_Cache = OpenGitCache();
    if (!k_Cache)
    {
        return std::unexpected(k_Cache.error());
    }
    const auto k_Where = CreateGitScratch(*k_Cache, "rev-", k_AllowFile);
    if (!k_Where)
    {
        return std::unexpected(k_Where.error());
    }
    const ScratchDir k_Cleanup{k_Where->m_Repository.parent_path()};
    auto fetched = RunGit(*k_Where, {"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"}, k_AllowFile);
    if (!fetched)
    {
        return std::unexpected(fetched.error());
    }
    if (fetched->m_ExitCode != 0)
    {
        return GitError("PKG0002", "git dependency fetch failed (exit " + std::to_string(fetched->m_ExitCode) +
                                       "): " + Shown(fetched->m_Err));
    }
    const auto k_Disambig =
        RunGit(*k_Where, {"rev-parse", "--disambiguate=" + revSpec}, k_AllowFile, k_GitLsRemoteLimit);
    if (!k_Disambig)
    {
        return std::unexpected(k_Disambig.error());
    }
    if (k_Disambig->m_ExitCode != 0 || k_Disambig->m_Truncated)
    {
        return GitError("PKG0002",
                        "git dependency short rev lookup failed for " + url + ": " + Shown(k_Disambig->m_Err));
    }
    std::vector<std::string> commits;
    for (size_t start = 0; start < k_Disambig->m_Out.size();)
    {
        auto end = k_Disambig->m_Out.find('\n', start);
        if (end == std::string_view::npos)
        {
            end = k_Disambig->m_Out.size();
        }
        auto line = k_Disambig->m_Out.substr(start, end - start);
        while (!line.empty() && line.back() == '\r')
        {
            line.pop_back();
        }
        start = end + 1;
        if (!ValidGitRev(line) || !line.starts_with(revSpec))
        {
            continue;
        }
        auto kind = RunGit(*k_Where, {"cat-file", "-t", "--", line}, k_AllowFile);
        if (!kind)
        {
            return std::unexpected(kind.error());
        }
        while (!kind->m_Out.empty() && (kind->m_Out.back() == '\n' || kind->m_Out.back() == '\r'))
        {
            kind->m_Out.pop_back();
        }
        if (kind->m_ExitCode == 0 && kind->m_Out == "commit")
        {
            commits.push_back(std::move(line));
            if (commits.size() >= 3)
            {
                break;
            }
        }
    }
    if (commits.empty())
    {
        return GitError("PKG0002", "git dependency short rev could not be resolved in " + url + ": " + revSpec);
    }
    if (commits.size() > 1)
    {
        return GitError("PKG0002", "ambiguous git dependency short rev '" + revSpec + "' in " + url +
                                       " (matches multiple commits: " + commits[0].substr(0, 12) + ", " +
                                       commits[1].substr(0, 12) + (commits.size() > 2 ? ", ..." : "") + ")");
    }
    std::string fullRev = commits[0];
    const auto k_Key = CacheKey(url, fullRev);
    auto directory = *k_Cache / k_Key;
    std::error_code error;
    if (!Fs::is_directory(directory, error))
    {
        auto checkout = RunGit(*k_Where, {"checkout", "-q", "--detach", fullRev, "--"}, k_AllowFile);
        if (!checkout)
        {
            return std::unexpected(checkout.error());
        }
        if (checkout->m_ExitCode != 0)
        {
            return GitError("PKG0002", "git dependency checkout failed (exit " + std::to_string(checkout->m_ExitCode) +
                                           "): " + Shown(checkout->m_Err));
        }
        Fs::rename(k_Where->m_Tree, directory, error);
        if (error && !Fs::is_directory(directory, error))
        {
            return GitError("PKG0002", "cannot publish the git dependency checkout " + directory.string());
        }
    }
    auto resolved = Fs::canonical(directory, error);
    if (error)
    {
        return GitError("PKG0002", "cannot resolve the git dependency checkout " + directory.string());
    }
    directory = std::move(resolved);
    if (!GitOrigin(directory))
    {
        auto sum = TryTreeChecksum(directory);
        if (!sum)
        {
            return std::unexpected(sum.error());
        }
        RegisterCheckout(directory, GitSource{url, fullRev, std::move(*sum)});
    }
    return fullRev;
}

auto GitOrigin(const Fs::path& root) -> const GitSource*
{
    auto& registry = Registry();
    const std::lock_guard k_Lock(registry.m_Mutex);
    const auto k_Found = registry.m_Sources.find(root);
    return k_Found == registry.m_Sources.end() ? nullptr : &k_Found->second;
}

auto FindGitLocation(const Fs::path& path) -> std::optional<GitLocation>
{
    std::error_code error;
    const auto k_Canonical = Fs::weakly_canonical(path, error);
    if (error)
    {
        return std::nullopt;
    }
    for (auto at = k_Canonical;; at = at.parent_path())
    {
        if (const auto* source = GitOrigin(at))
        {
            auto subdir = k_Canonical.lexically_relative(at).generic_string();
            return GitLocation{source, at, subdir == "." ? std::string{} : std::move(subdir)};
        }
        if (!at.has_relative_path() || at == at.parent_path())
        {
            return std::nullopt;
        }
    }
}

} // namespace Agni::Project
