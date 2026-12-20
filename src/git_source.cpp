#include "git_source.hpp"
#include "package/git/Internal.hpp"
#include "support/tool_name.h"

#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace crux::project {
namespace fs = std::filesystem;
namespace {

using git_internal::cache_key;
using git_internal::check_fetch_allowed;
using git_internal::check_source;
using git_internal::create_git_scratch;
using git_internal::fail;
using git_internal::git_ls_remote_limit;
using git_internal::max_git_url;
using git_internal::open_git_cache;
using git_internal::parse_ls_remote_lines;
using git_internal::registry;
using git_internal::remove_tree;
using git_internal::require_clean_config_git;
using git_internal::run_git;
using git_internal::Scratch;
using git_internal::ScratchDir;
using git_internal::shown;
using git_internal::temporary_suffix;

// The fetch itself: init a work tree whose git directory sits beside it, fetch exactly `rev`
// (shallow first; a server that refuses a hash want gets a full fetch), verify the commit, check
// it out; the tree holds only the package's files (no `.git` link).
void fetch_into(const fs::path& scratch, const std::string& url, const std::string& rev) {
    const Scratch where{scratch / "no-hooks", scratch / "repo.git", scratch / "tree",
                        scratch / "no-config"};
    const auto& tree = where.tree;
    const auto failed = [&](const char* step, const ProcessOutput& output) {
        const auto detail = shown(output.err);
        fail("PKG0002", std::string("git dependency ") + step + " failed (exit " +
                            std::to_string(output.exit_code) + "): " + detail);
    };
    require_clean_config_git(where);
    std::error_code made;
    fs::create_directories(tree, made);
    if (made) {
        fail("PKG0002", "cannot create the git checkout directory " + tree.string());
    }
    const bool allow_file = url.starts_with("file://");
    if (auto init = run_git(where, {"init", "-q"}, allow_file); init.exit_code != 0) {
        failed("init", init);
    }
    const auto in_tree = [&](const std::vector<std::string>& arguments) {
        return run_git(where, arguments, allow_file);
    };
    if (auto shallow = in_tree({"fetch", "-q", "--depth", "1", "--no-tags", "--", url, rev});
        shallow.exit_code != 0) {
        if (auto full = in_tree({"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"});
            full.exit_code != 0) {
            failed("fetch", full);
        }
    }
    auto commit = in_tree({"rev-parse", "--verify", "-q", rev + "^{commit}", "--"});
    if (commit.exit_code != 0 || commit.out.substr(0, rev.size()) != rev) {
        fail("PKG0002", "git dependency rev is not a commit of that repository: " + rev);
    }
    if (auto checkout = in_tree({"checkout", "-q", "--detach", rev, "--"});
        checkout.exit_code != 0) {
        failed("checkout", checkout);
    }
    // The git directory sits beside the tree and no `.git` link is written into it.
}

} // namespace

void discard_git_checkout(const std::string& url, const std::string& rev) {
    check_source(url, rev);
    const auto cache = open_git_cache();
    const auto directory = cache / cache_key(url, rev);
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        return;
    }
    // Renamed aside first: a concurrent reader sees the old tree or none, never a partial one.
    const auto aside = cache / (cache_key(url, rev) + ".old-" + temporary_suffix());
    fs::rename(directory, aside, error);
    if (error) {
        fail("PKG0002", "cannot discard the cached git checkout " + directory.string());
    }
    remove_tree(aside);
}

fs::path git_checkout(const std::string& url, const std::string& rev, GitFetch fetch) {
    check_source(url, rev);
    const auto cache = open_git_cache();
    const auto key = cache_key(url, rev);
    auto directory = cache / key;
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        if (fetch == GitFetch::offline) {
            fail("PKG0002",
                 "git dependency is not in the cache and --offline forbids fetching: " + url);
        }
        if (fetch == GitFetch::unprepared) {
            fail("PKG0007", "dependencies are not prepared; run " + std::string(tool_name) +
                                " fetch explicitly before checking");
        }
        fs::create_directories(cache, error);
        const auto scratch = cache / (key + ".tmp-" + temporary_suffix());
        fs::create_directories(scratch, error);
        if (error) {
            fail("PKG0002", "cannot create the git dependency cache " + cache.string());
        }
        try {
            fetch_into(scratch, url, rev);
            fs::rename(scratch / "tree", directory, error);
            // Lost a race with another fetch of the same key: its tree is the same commit.
            if (error && !fs::is_directory(directory)) {
                fail("PKG0002", "cannot publish the git dependency checkout " + directory.string());
            }
        } catch (...) {
            remove_tree(scratch);
            throw;
        }
        remove_tree(scratch);
    }
    directory = fs::canonical(directory);
    if (const auto found = registry().find(directory); found != registry().end()) {
        return directory;
    }
    registry().emplace(directory, GitSource{url, rev, tree_checksum(directory)});
    return directory;
}

std::string git_resolve_tag(const std::string& url, const std::string& tag, GitFetch fetch) {
    if (!valid_git_ref(tag)) {
        fail("PKG0001", "git dependency tag must be 1..256 bytes of safe printable ASCII "
                        "without spaces, '..', or leading '-'");
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const std::string ref = "refs/tags/" + tag;
    const auto out = run_git(where, {"ls-remote", "--tags", "--", url, ref, ref + "^{}"},
                             url.starts_with("file://"), git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    std::string direct, peeled;
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (line_ref == ref + "^{}") {
            peeled = oid;
        } else if (line_ref == ref) {
            direct = oid;
        }
    }
    const std::string& chosen = !peeled.empty() ? peeled : direct;
    if (chosen.empty()) {
        fail("PKG0002", "git tag '" + tag + "' not found in " + url);
    }
    return chosen;
}

std::string git_resolve_branch(const std::string& url, const std::string& branch, GitFetch fetch) {
    if (!valid_git_ref(branch)) {
        fail("PKG0001", "git dependency branch must be 1..256 bytes of safe printable ASCII "
                        "without spaces, '..', or leading '-'");
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const std::string ref = "refs/heads/" + branch;
    const auto out = run_git(where, {"ls-remote", "--heads", "--", url, ref},
                             url.starts_with("file://"), git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (line_ref == ref) {
            return oid;
        }
    }
    fail("PKG0002", "git branch '" + branch + "' not found in " + url);
}

std::vector<GitTagRef> git_list_tags(const std::string& url, GitFetch fetch) {
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "ls-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    const auto out = run_git(where, {"ls-remote", "--tags", "--", url}, url.starts_with("file://"),
                             git_ls_remote_limit);
    if (out.exit_code != 0 || out.truncated) {
        fail("PKG0002", "git ls-remote failed for " + url + ": " + shown(out.err));
    }
    std::map<std::string, std::pair<std::string, std::string>> by_tag;
    constexpr std::string_view prefix = "refs/tags/";
    for (const auto& [oid, line_ref] : parse_ls_remote_lines(out.out)) {
        if (!line_ref.starts_with(prefix)) {
            continue;
        }
        auto name = line_ref.substr(prefix.size());
        const bool is_peeled = name.ends_with("^{}");
        if (is_peeled) {
            name.resize(name.size() - 3);
        }
        if (!valid_git_ref(name)) {
            continue;
        }
        auto& slot = by_tag[name];
        if (is_peeled) {
            slot.second = oid;
        } else {
            slot.first = oid;
        }
    }
    std::vector<GitTagRef> result;
    result.reserve(by_tag.size());
    for (auto& [tag, oids] : by_tag) {
        std::string chosen = !oids.second.empty() ? std::move(oids.second) : std::move(oids.first);
        if (!chosen.empty()) {
            result.push_back({tag, std::move(chosen)});
        }
    }
    return result;
}

std::string git_resolve_short_rev(const std::string& url, const std::string& rev_spec,
                                  GitFetch fetch) {
    if (!valid_git_url(url)) {
        fail("PKG0001", "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                        "at most " +
                            std::to_string(max_git_url) +
                            " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!valid_git_rev_spec(rev_spec)) {
        fail("PKG0001", "git dependency rev must be a 7- to 64-digit lower-case hex commit hash");
    }
    if (valid_git_rev(rev_spec)) {
        return rev_spec;
    }
    check_fetch_allowed(url, fetch);
    const bool allow_file = url.starts_with("file://");
    const auto cache = open_git_cache();
    const auto where = create_git_scratch(cache, "rev-", allow_file);
    const ScratchDir cleanup{where.repository.parent_path()};
    if (auto fetched = run_git(
            where, {"fetch", "-q", "--no-tags", "--", url, "+refs/*:refs/fetched/*"}, allow_file);
        fetched.exit_code != 0) {
        fail("PKG0002", "git dependency fetch failed (exit " + std::to_string(fetched.exit_code) +
                            "): " + shown(fetched.err));
    }
    const auto disambig = run_git(where, {"rev-parse", "--disambiguate=" + rev_spec}, allow_file,
                                  git_ls_remote_limit);
    if (disambig.exit_code != 0 || disambig.truncated) {
        fail("PKG0002",
             "git dependency short rev lookup failed for " + url + ": " + shown(disambig.err));
    }
    std::vector<std::string> commits;
    for (size_t start = 0; start < disambig.out.size();) {
        auto end = disambig.out.find('\n', start);
        if (end == std::string_view::npos) {
            end = disambig.out.size();
        }
        auto line = disambig.out.substr(start, end - start);
        while (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        start = end + 1;
        if (!valid_git_rev(line) || !line.starts_with(rev_spec)) {
            continue;
        }
        auto kind = run_git(where, {"cat-file", "-t", "--", line}, allow_file);
        while (!kind.out.empty() && (kind.out.back() == '\n' || kind.out.back() == '\r')) {
            kind.out.pop_back();
        }
        if (kind.exit_code == 0 && kind.out == "commit") {
            commits.push_back(std::move(line));
            if (commits.size() >= 3) {
                break;
            }
        }
    }
    if (commits.empty()) {
        fail("PKG0002",
             "git dependency short rev could not be resolved in " + url + ": " + rev_spec);
    }
    if (commits.size() > 1) {
        fail("PKG0002", "ambiguous git dependency short rev '" + rev_spec + "' in " + url +
                            " (matches multiple commits: " + commits[0].substr(0, 12) + ", " +
                            commits[1].substr(0, 12) + (commits.size() > 2 ? ", ..." : "") + ")");
    }
    const std::string full_rev = commits[0];
    const auto key = cache_key(url, full_rev);
    auto directory = cache / key;
    std::error_code error;
    if (!fs::is_directory(directory, error)) {
        if (auto checkout =
                run_git(where, {"checkout", "-q", "--detach", full_rev, "--"}, allow_file);
            checkout.exit_code != 0) {
            fail("PKG0002", "git dependency checkout failed (exit " +
                                std::to_string(checkout.exit_code) + "): " + shown(checkout.err));
        }
        fs::rename(where.tree, directory, error);
        if (error && !fs::is_directory(directory)) {
            fail("PKG0002", "cannot publish the git dependency checkout " + directory.string());
        }
    }
    directory = fs::canonical(directory);
    if (!registry().contains(directory)) {
        registry().emplace(directory, GitSource{url, full_rev, tree_checksum(directory)});
    }
    return full_rev;
}

const GitSource* git_origin(const fs::path& root) {
    const auto found = registry().find(root);
    return found == registry().end() ? nullptr : &found->second;
}

std::optional<GitLocation> git_location(const fs::path& path) {
    std::error_code error;
    const auto canonical = fs::weakly_canonical(path, error);
    if (error) {
        return std::nullopt;
    }
    for (auto at = canonical;; at = at.parent_path()) {
        if (const auto* source = git_origin(at)) {
            auto subdir = canonical.lexically_relative(at).generic_string();
            return GitLocation{source, at, subdir == "." ? std::string{} : std::move(subdir)};
        }
        if (!at.has_relative_path() || at == at.parent_path()) {
            return std::nullopt;
        }
    }
}

} // namespace crux::project
