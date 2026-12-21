#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "package/Error.hpp"

// RF2.c PK.1 (docs/history.md#packages `## PK.1 Git dependencies`): git + rev
// dependencies. A checkout lives in a content-addressed cache keyed by (url, rev), without its
// `.git` directory; its tree checksum is what agni.lock pins. Fetched content is untrusted: no
// hooks, filters or submodules run, links and special files are refused, and the checksum is
// checked before any manifest in the tree is read.
namespace Agni::Project
{
struct GitSource
{
    std::string m_Url, m_Rev, m_Checksum; // checksum: BLAKE3 tree digest, 64 lower-case hex
};
// Whether a missing checkout may be fetched now: `agni fetch` / build without `--offline`.
enum class GitFetch
{
    Allowed,
    Offline,
    Unprepared
};
// https://, ssh://, file://, or SCP-style user@host:path URLs only, at most 2048 bytes of
// printable ASCII without spaces, backslash, brackets, or leading '-' (never read as a git option).
auto ValidGitUrl(std::string_view url) -> bool;
// A full commit hash: 40 (SHA-1) or 64 (SHA-256) lower-case hex digits; branch and tag names are
// refused so the lock always pins content.
auto ValidGitRev(std::string_view rev) -> bool;
// Manifest `rev` selector (G0.1): a full 40/64-hex commit hash or a short 7..63-hex prefix.
auto ValidGitRevSpec(std::string_view rev) -> bool;
// Manifest `tag` / `branch` selector (G0.1): 1..256 bytes of safe printable ASCII without
// whitespace, control bytes, leading '-', '..', '//', '@{', '.lock', or git ref metacharacters.
auto ValidGitRef(std::string_view ref) -> bool;
// Manifest `subdir` selector (G0.1): 1..256 bytes, `/`-separated relative segments without
// whitespace, control bytes, leading '-', '.', '..', '\', or ':'.
auto ValidGitSubdir(std::string_view subdir) -> bool;
// Manifest `package` selector (G0.1): 1..256 bytes of [A-Za-z0-9_-], no leading '-', no '..'.
auto ValidGitPackageName(std::string_view package) -> bool;

// G0.1 SemVer 2.0.0 version and requirement matching (Cargo/CPM style).
struct SemVer
{
    uint64_t m_Major = 0, m_Minor = 0, m_Patch = 0;
    std::vector<std::string> m_Pre;
    auto operator==(const SemVer& other) const -> bool;
    auto operator<(const SemVer& other) const -> bool;
    auto operator<=(const SemVer& other) const -> bool
    {
        return *this < other || *this == other;
    }
    auto operator>(const SemVer& other) const -> bool
    {
        return other < *this;
    }
    auto operator>=(const SemVer& other) const -> bool
    {
        return !(*this < other);
    }
};
auto ParseSemver(std::string_view text) -> std::optional<SemVer>;
auto ValidSemverReq(std::string_view req) -> bool;
auto SemverReqMatches(const SemVer& version, std::string_view req) -> bool;

struct GitTagRef
{
    std::string m_Tag;
    std::string m_Rev;
};
// Resolves a tag or branch via `git ls-remote` (clean config, `--` separator, bounded output).
// Prefers peeled `^{}` commit OIDs for annotated tags.
[[nodiscard]]
auto TryGitResolveTag(const std::string& url, const std::string& tag, GitFetch fetch)
    -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryGitResolveBranch(const std::string& url, const std::string& branch, GitFetch fetch)
    -> std::expected<std::string, Error>;
[[nodiscard]]
auto TryGitListTags(const std::string& url, GitFetch fetch) -> std::expected<std::vector<GitTagRef>, Error>;
// Resolves a manifest `rev` spec (full 40/64-hex or short 7..63-hex prefix) to a full commit hash,
// fetching and caching the checkout if short and not yet cached.
[[nodiscard]]
auto TryGitResolveShortRev(const std::string& url, const std::string& revSpec, GitFetch fetch)
    -> std::expected<std::string, Error>;
// Selects the highest semver tag from `tags` matching `reqs` (using `<package>-vX.Y.Z` /
// `<package>-X.Y.Z` when `package` is set and any such tag exists; or `<subdir_basename>-vX.Y.Z` /
// `<subdir_basename>-X.Y.Z` when `subdir` basename is set and matches `reqs`; else bare `vX.Y.Z` /
// `X.Y.Z`).
auto SelectSemverTag(const std::vector<GitTagRef>& tags, const std::vector<std::string>& reqs,
                     std::string_view package = {}, std::string_view subdir = {}) -> std::optional<GitTagRef>;
auto GitSubdirBasename(std::string_view subdir) -> std::string_view;
// Returns true if `tag` is a semver tag (for `package` if non-empty) matching all `reqs`.
auto TagMatchesSemverReqs(std::string_view tag, const std::vector<std::string>& reqs, std::string_view package = {},
                          bool hasPkgPrefixedTags = false) -> bool;
auto HasPackageSemverTags(const std::vector<GitTagRef>& tags, std::string_view package) -> bool;
auto HasPackageSemverTags(const std::vector<std::string>& tags, std::string_view package) -> bool;
// `$AGNI_HOME/git` when AGNI_HOME is set (absolute), else `%LOCALAPPDATA%\agni\git` on Windows
// and `$XDG_CACHE_HOME/agni/git` (else `~/.cache/agni/git`) elsewhere.
[[nodiscard]]
auto TryGitCacheRoot() -> std::expected<std::filesystem::path, Error>;
// The canonical checkout of (url, rev), fetched first when missing and `fetch` allows it. The
// tree is checked (regular files and directories only) and its checksum computed once per
// process; the result is registered for git_origin.
[[nodiscard]]
auto TryGitCheckout(const std::string& url, const std::string& rev, GitFetch fetch)
    -> std::expected<std::filesystem::path, Error>;
// `agni update ALIAS` (D-B19): removes the cached checkout of (url, rev) so the next
// git_checkout fetches it again. Same URL / rev checks as git_checkout; a missing entry is fine.
[[nodiscard]]
auto TryDiscardGitCheckout(const std::string& url, const std::string& rev) -> std::expected<void, Error>;
// The source a git_checkout result came from, or null for any other directory.
auto GitOrigin(const std::filesystem::path& root) -> const GitSource*;
// Where `path` sits in a fetched checkout: the checkout's source and root, and `path` relative to
// that root (generic form; empty at the root itself). Null for a path outside every checkout
// fetched by this process. A package nested in a checkout (a multi-package repository) takes its
// identity and containment from here, not from its own root.
struct GitLocation
{
    const GitSource* m_Source;
    std::filesystem::path m_Checkout;
    std::string m_Subdir;
};
auto FindGitLocation(const std::filesystem::path& path) -> std::optional<GitLocation>;
// BLAKE3 over the sorted (relative path, size, bytes) of every regular file under `root`; a
// symlink, junction or special file is PKG0007.
[[nodiscard]]
auto TryTreeChecksum(const std::filesystem::path& root) -> std::expected<std::string, Error>;
} // namespace Agni::Project
