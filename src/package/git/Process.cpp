#include "package/git/Internal.hpp"

#include "base/hash.h"
#include "platform/environment.h"
#include "platform/subprocess.h"
#include "support/tool_name.h"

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

namespace crux::project {
namespace git_internal {

// H5.5 rule: fetched names and git's own messages are untrusted text in a diagnostic; shown as
// at most 256 bytes of printable ASCII (other bytes become '?').
std::string shown(std::string_view text) {
    std::string result(text.substr(0, 256));
    std::replace_if(
        result.begin(), result.end(),
        [](char c) {
            return c != '\n' && (static_cast<unsigned char>(c) < 0x20 || c == 0x7f ||
                                 static_cast<unsigned char>(c) > 0x7f);
        },
        '?');
    return result;
}

bool lower_hex(std::string_view text) {
    return std::all_of(text.begin(), text.end(),
                       [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

bool is_digits(std::string_view s) {
    return !s.empty() &&
           std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::map<fs::path, GitSource>& registry() {
    static std::map<fs::path, GitSource> sources;
    return sources;
}

std::optional<fs::path> absolute_environment(const char* name) {
    const auto value = TryEnvironmentValue(name);
    if (!value || !*value || (*value)->empty()) {
        return std::nullopt;
    }
    fs::path path(**value);
    return path.is_absolute() ? std::optional<fs::path>(path) : std::nullopt;
}

std::optional<fs::path> absolute_agni_env_path(const char* suffix) {
    const auto value = TryAgniEnv(suffix);
    if (!value || !*value || (*value)->empty()) {
        return std::nullopt;
    }
    fs::path path(**value);
    return path.is_absolute() ? std::optional<fs::path>(path) : std::nullopt;
}

// AGNI_GIT (fallback CRUX_GIT) names the program; otherwise the first `git` on PATH. The spawn
// helpers take a path (no shell, no PATH search), so the lookup is ours.
std::expected<std::string, Error> git_program() {
    if (const auto chosen = absolute_agni_env_path("GIT")) {
        return chosen->string();
    }
#ifdef _WIN32
    constexpr char separator = ';';
    constexpr const char* name = "git.exe";
#else
    constexpr char separator = ':';
    constexpr const char* name = "git";
#endif
    const auto path_val = TryEnvironmentValue("PATH");
    if (!path_val) {
        return git_error("PKG0002", path_val.error());
    }
    const auto path = path_val->value_or(std::string{});
    for (size_t start = 0; start <= path.size();) {
        auto end = path.find(separator, start);
        if (end == std::string::npos) {
            end = path.size();
        }
        const auto directory = path.substr(start, end - start);
        start = end + 1;
        if (directory.empty()) {
            continue;
        }
        std::error_code error;
        const auto candidate = fs::path(directory) / name;
        if (candidate.is_absolute() && fs::is_regular_file(candidate, error)) {
            return candidate.string();
        }
    }
    return git_error("PKG0002",
                     "git dependencies need a git program on PATH (or an absolute AGNI_GIT)");
}

// Repository-locating variables git exports to its hooks, and the variables that inject
// configuration (`git -c` from a parent git, GIT_CONFIG_COUNT / _KEY_n / _VALUE_n); a child
// must not inherit them.
const std::vector<std::string>& git_location_variables() {
    static const std::vector<std::string> names = {"GIT_DIR",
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
    return names;
}

// D-B18: git runs with a clean configuration. The system and the user's global config files are
// never read (no credential helper, `url.<base>.insteadOf` rewrite, hooks path, alias or filter
// from them), and git never prompts on the terminal (a private https repository fails instead of
// hanging; ssh keys / agents still work, they are not git config).
std::vector<std::pair<std::string, std::string>> git_clean_configuration(const Scratch& where) {
    return {{"GIT_CONFIG_NOSYSTEM", "1"},
            {"GIT_CONFIG_GLOBAL", where.config.string()},
            {"GIT_TERMINAL_PROMPT", "0"}};
}

// `git version 2.45.1.windows.1` -> {2, 45}; nullopt when the text has no such prefix.
std::optional<std::pair<unsigned, unsigned>> parse_git_version(std::string_view text) {
    constexpr std::string_view prefix = "git version ";
    if (!text.starts_with(prefix)) {
        return std::nullopt;
    }
    text.remove_prefix(prefix.size());
    const auto number = [&]() -> std::optional<unsigned> {
        unsigned value = 0;
        size_t digits = 0;
        while (digits < text.size() && digits < 6 && text[digits] >= '0' && text[digits] <= '9') {
            value = value * 10 + static_cast<unsigned>(text[digits] - '0');
            ++digits;
        }
        text.remove_prefix(digits);
        return digits == 0 ? std::nullopt : std::optional<unsigned>(value);
    };
    const auto major = number();
    if (!major || text.empty() || text.front() != '.') {
        return std::nullopt;
    }
    text.remove_prefix(1);
    const auto minor = number();
    if (!minor) {
        return std::nullopt;
    }
    return std::pair{*major, *minor};
}

// GIT_CONFIG_GLOBAL (the clean-config rule above) needs git 2.32: an older git ignores it and
// reads the user's global config file, so fetching with one is refused, never silently unclean.
// Checked once per program per process.
std::expected<void, Error> require_clean_config_git(const Scratch& where) {
    static std::map<std::string, bool> checked;
    const auto program = git_program();
    if (!program) {
        return std::unexpected(program.error());
    }
    if (checked.contains(*program)) {
        return {};
    }
    const auto configuration = git_clean_configuration(where);
    const auto output = TryCaptureProcess({*program, "--version"}, git_output_limit, false,
                                          git_timeout_ms, nullptr, &git_location_variables(),
                                          &configuration);
    if (!output) {
        return git_error("PKG0002", "git could not run: " + output.error());
    }
    const auto version = parse_git_version(output->out);
    if (output->exit_code != 0 || !version || *version < std::pair<unsigned, unsigned>{2, 32}) {
        return git_error("PKG0002",
                         "git dependencies need git 2.32 or newer (an older git ignores "
                         "GIT_CONFIG_GLOBAL and would read your global git config); found: " +
                             shown(output->out.substr(0, output->out.find('\n'))));
    }
    checked.emplace(*program, true);
    return {};
}

std::expected<ProcessOutput, Error> run_git(const Scratch& where,
                                            const std::vector<std::string>& arguments,
                                            bool allow_file_protocol, size_t output_limit) {
    const auto program = git_program();
    if (!program) {
        return std::unexpected(program.error());
    }
    std::vector<std::string> command = {*program,
                                        "--git-dir=" + where.repository.string(),
                                        "--work-tree=" + where.tree.string(),
                                        "-c",
                                        "core.hooksPath=" + where.hooks.string(),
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
                                        allow_file_protocol ? "protocol.file.allow=always"
                                                            : "protocol.file.allow=never",
                                        "-c",
                                        "advice.detachedHead=false",
                                        "-c",
                                        "init.defaultBranch=main"};
    command.insert(command.end(), arguments.begin(), arguments.end());
    const auto configuration = git_clean_configuration(where);
    auto output = TryCaptureProcess(command, output_limit, false, git_timeout_ms, nullptr,
                                    &git_location_variables(), &configuration);
    if (!output) {
        return git_error("PKG0002", "git could not run: " + output.error());
    }
    return std::move(*output);
}

void remove_tree(const fs::path& path) noexcept {
    // Git writes its object files read-only; clear that so removal works on Windows too.
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(path, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        std::error_code ignored;
        if (!it->is_symlink(ignored)) {
            fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add, ignored);
        }
    }
    fs::remove_all(path, error);
}

ScratchDir::~ScratchDir() {
    if (!path.empty()) {
        remove_tree(path);
        path.clear();
    }
}

std::string temporary_suffix() {
    std::random_device device;
    std::uniform_int_distribution<uint64_t> pick;
    return HashHex(std::to_string(pick(device)) + std::to_string(pick(device))).substr(0, 16);
}

std::string cache_key(const std::string& url, const std::string& rev) {
    return HashHex(url + '\n' + rev).substr(0, 32);
}

std::expected<void, Error> check_source(const std::string& url, const std::string& rev) {
    if (!valid_git_url(url)) {
        return git_error("PKG0001",
                         "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                         "at most " +
                             std::to_string(max_git_url) +
                             " bytes without spaces, '\\', brackets, or control characters");
    }
    if (!valid_git_rev(rev)) {
        return git_error("PKG0001",
                         "git dependency rev must be a full 40- or 64-digit lower-case commit hash "
                         "(branches and tags are not pinned content)");
    }
    return {};
}

// A discard renames the checkout to `<key>.old-<suffix>` and then removes it; a process killed
// between the two leaves that directory. The first cache open of a process removes such
// leftovers (never `.tmp-` scratch: that may be another process's fetch in flight).
std::expected<fs::path, Error> open_git_cache() {
    static bool swept = false;
    auto cache = try_git_cache_root();
    if (!cache) {
        return cache;
    }
    if (swept) {
        return cache;
    }
    swept = true;
    std::error_code error;
    std::vector<fs::path> leftovers;
    for (auto it = fs::directory_iterator(*cache, error); !error && it != fs::directory_iterator();
         it.increment(error)) {
        const auto name = it->path().filename().string();
        const auto dot = name.find(".old-");
        std::error_code ignored;
        if (dot == 32 && lower_hex(std::string_view(name).substr(0, 32)) &&
            it->is_directory(ignored) && !it->is_symlink(ignored)) {
            leftovers.push_back(it->path());
        }
    }
    for (const auto& path : leftovers) {
        remove_tree(path);
    }
    return cache;
}

std::expected<Scratch, Error> create_git_scratch(const fs::path& cache, const std::string& prefix,
                                                 bool allow_file_protocol) {
    std::error_code error;
    fs::create_directories(cache, error);
    const auto scratch_root = cache / (prefix + temporary_suffix());
    const Scratch where{scratch_root / "no-hooks", scratch_root / "repo.git", scratch_root / "tree",
                        scratch_root / "no-config"};
    ScratchDir cleanup{scratch_root};
    fs::create_directories(where.tree, error);
    if (error) {
        return git_error("PKG0002", "cannot create the git scratch directory " + where.tree.string());
    }
    if (auto ok = require_clean_config_git(where); !ok) {
        return std::unexpected(ok.error());
    }
    auto init = run_git(where, {"init", "-q"}, allow_file_protocol);
    if (!init) {
        return std::unexpected(init.error());
    }
    if (init->exit_code != 0) {
        return git_error("PKG0002", "git dependency init failed (exit " +
                                        std::to_string(init->exit_code) +
                                        "): " + shown(init->err));
    }
    cleanup.release();
    return where;
}

std::expected<void, Error> check_fetch_allowed(const std::string& url, GitFetch fetch) {
    if (!valid_git_url(url)) {
        return git_error("PKG0001",
                         "git dependency URLs use https://, ssh://, file://, or user@host:path, "
                         "at most " +
                             std::to_string(max_git_url) +
                             " bytes without spaces, '\\', brackets, or control characters");
    }
    if (fetch == GitFetch::offline) {
        return git_error("PKG0002",
                         "git dependency is not in the cache and --offline forbids fetching: " + url);
    }
    if (fetch == GitFetch::unprepared) {
        return git_error("PKG0007", "dependencies are not prepared; run " +
                                        std::string(tool_name) +
                                        " fetch explicitly before checking");
    }
    return {};
}

std::vector<std::pair<std::string, std::string>> parse_ls_remote_lines(std::string_view out) {
    std::vector<std::pair<std::string, std::string>> entries;
    for (size_t pos = 0; pos < out.size();) {
        auto nl = out.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = out.size();
        }
        auto line = out.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1);
        }
        pos = nl + 1;
        if (line.empty()) {
            continue;
        }
        const auto tab = line.find('\t');
        if (tab == std::string_view::npos) {
            continue;
        }
        const auto oid = line.substr(0, tab);
        const auto ref = line.substr(tab + 1);
        if (!valid_git_rev(oid) || ref.empty()) {
            continue;
        }
        entries.emplace_back(std::string(oid), std::string(ref));
    }
    return entries;
}

} // namespace git_internal

namespace fs = std::filesystem;

std::expected<fs::path, Error> try_git_cache_root() {
    if (const auto home = git_internal::absolute_agni_env_path("HOME")) {
        return *home / "git";
    }
#ifdef _WIN32
    if (const auto local = git_internal::absolute_environment("LOCALAPPDATA")) {
        return *local / "agni" / "git";
    }
#else
    if (const auto xdg = git_internal::absolute_environment("XDG_CACHE_HOME")) {
        return *xdg / "agni" / "git";
    }
    if (const auto home = git_internal::absolute_environment("HOME")) {
        return *home / ".cache" / "agni" / "git";
    }
#endif
    return git_internal::git_error(
        "PKG0002", "cannot locate the git dependency cache; set AGNI_HOME to an absolute path");
}

// Wave R6: remove once cli/lsp switch to Try*
fs::path git_cache_root() {
    auto result = try_git_cache_root();
    if (!result) throw result.error();
    return std::move(*result);
}

std::expected<std::string, Error> try_tree_checksum(const fs::path& root) {
    std::vector<std::pair<std::string, fs::path>> files;
    std::error_code error;
    for (auto it = fs::recursive_directory_iterator(root, error);
         !error && it != fs::recursive_directory_iterator(); it.increment(error)) {
        const auto status = it->symlink_status(error);
        if (error) {
            break;
        }
        // A link or junction could point outside the checkout; git with core.symlinks=false
        // writes none, so one here means the cache was tampered with.
        if (fs::is_symlink(status) || (!fs::is_regular_file(status) && !fs::is_directory(status))) {
            return git_internal::git_error(
                "PKG0007", "git dependency checkout holds a link or special file: " +
                               git_internal::shown(it->path().lexically_relative(root).generic_string()));
        }
        if (fs::is_regular_file(status)) {
            files.emplace_back(it->path().lexically_relative(root).generic_string(), it->path());
        }
    }
    if (error) {
        return git_internal::git_error("PKG0007",
                                       "cannot read the git dependency checkout " + root.string());
    }
    std::sort(files.begin(), files.end());
    Hasher hasher;
    hasher.Update("crux-git-tree-1\n");
    std::vector<char> buffer(1 << 16);
    for (const auto& [name, path] : files) {
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            return git_internal::git_error("PKG0007", "cannot read the git dependency file " +
                                                          git_internal::shown(name));
        }
        const auto size = fs::file_size(path, error);
        if (error) {
            return git_internal::git_error("PKG0007", "cannot read the git dependency file " +
                                                          git_internal::shown(name));
        }
        hasher.Update(name).Update("\0", 1).Update(std::to_string(size)).Update("\0", 1);
        uint64_t seen = 0;
        while (input) {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto got = static_cast<size_t>(input.gcount());
            seen += got;
            hasher.Update(buffer.data(), got);
        }
        if (seen != size) {
            return git_internal::git_error("PKG0007",
                                           "git dependency file changed while it was read: " +
                                               git_internal::shown(name));
        }
    }
    return hasher.GetHexDigest();
}

// Wave R6: remove once cli/lsp switch to Try*
std::string tree_checksum(const fs::path& root) {
    auto result = try_tree_checksum(root);
    if (!result) throw result.error();
    return std::move(*result);
}

} // namespace crux::project
