#pragma once

#include "git_source.hpp"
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

namespace Agni::project::git_internal {

namespace fs = std::filesystem;

[[nodiscard]] inline std::unexpected<Error> git_error(const std::string& code,
                                                      const std::string& message) {
    return std::unexpected<Error>(Error(code, message));
}

inline constexpr size_t max_git_url = 2048;
inline constexpr size_t max_git_selector_bytes = 256;
// Bounded child output (diagnostics excerpt it) and a deadline per git step (a hung server).
inline constexpr size_t git_output_limit = size_t{64} * 1024;
inline constexpr size_t git_ls_remote_limit = size_t{4} * 1024 * 1024;
inline constexpr unsigned git_timeout_ms = 10 * 60 * 1000;

std::string shown(std::string_view text);
bool lower_hex(std::string_view text);
bool is_digits(std::string_view s);
std::map<fs::path, GitSource>& registry();
std::optional<fs::path> absolute_environment(const char* name);
std::optional<fs::path> absolute_agni_env_path(const char* suffix);
[[nodiscard]] std::expected<std::string, Error> git_program();

// Every git call: no hooks, no fsmonitor, no symlinks, no end-of-line or LFS rewriting (the
// checksum must not depend on the host), no submodules, fsck on received objects, and only the
// https / ssh / file transports (never ext:: or other helpers).
// Where one fetch works. The repository and work tree are named on every call: a command-line
// flag beats the environment, so a GIT_DIR the user's shell (a pre-push hook, say) exported can
// never point these calls at the user's own repository.
struct Scratch {
    fs::path hooks; // never created: no hook can exist
    fs::path repository, tree;
    fs::path config; // never created: the child's (empty) global config file
};

struct ScratchDir {
    fs::path path;
    ScratchDir(const ScratchDir&) = delete;
    ScratchDir& operator=(const ScratchDir&) = delete;
    explicit ScratchDir(fs::path p) : path(std::move(p)) {}
    ~ScratchDir();
    void release() noexcept {
        path.clear();
    }
};

const std::vector<std::string>& git_location_variables();
std::vector<std::pair<std::string, std::string>> git_clean_configuration(const Scratch& where);
std::optional<std::pair<unsigned, unsigned>> parse_git_version(std::string_view text);
[[nodiscard]] std::expected<void, Error> require_clean_config_git(const Scratch& where);
[[nodiscard]] std::expected<ProcessOutput, Error> run_git(
    const Scratch& where, const std::vector<std::string>& arguments,
    bool allow_file_protocol = false, size_t output_limit = git_output_limit);
void remove_tree(const fs::path& path) noexcept;
std::string temporary_suffix();
std::string cache_key(const std::string& url, const std::string& rev);
[[nodiscard]] std::expected<void, Error> check_source(const std::string& url,
                                                      const std::string& rev);
[[nodiscard]] std::expected<fs::path, Error> open_git_cache();
[[nodiscard]] std::expected<Scratch, Error> create_git_scratch(const fs::path& cache,
                                                               const std::string& prefix,
                                                               bool allow_file_protocol = false);
[[nodiscard]] std::expected<void, Error> check_fetch_allowed(const std::string& url,
                                                             GitFetch fetch);
std::vector<std::pair<std::string, std::string>> parse_ls_remote_lines(std::string_view out);

} // namespace Agni::project::git_internal
