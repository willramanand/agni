#ifndef AGNI_SRC_FFI_C_INTEROP_CONFIG_H_
#define AGNI_SRC_FFI_C_INTEROP_CONFIG_H_


#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::bind_c {

struct ValidatedHeaderSpec {
    std::string inner_path;
    bool is_angled_system = false;
};

struct ResolvedPkgConfig {
    std::vector<std::string> include_dirs;
    std::vector<std::string> system_includes;
    std::vector<std::string> defines;
    std::vector<std::string> libs;
    std::vector<std::string> library_dirs;
};

// Validates an import C header specifier ("foo/bar.h" or "<vulkan/vulkan.h>").
// Rejects leading '/', '\\', drive letters, UNC paths, NUL/control chars, and '.' / '..' segments.
std::optional<ValidatedHeaderSpec> validate_header_spec(std::string_view raw_spec,
                                                        std::string& error);

// Canonicalizes `path` (weakly_canonical over absolute), returning empty on error.
std::filesystem::path canonical_confined_path(const std::filesystem::path& path);

// Returns true iff `candidate` equals or lies strictly underneath canonical `root`.
bool path_within_root(const std::filesystem::path& candidate, const std::filesystem::path& root);

// Confines a path against at least one canonical root in `allowed_roots`.
bool path_within_any_root(const std::filesystem::path& candidate,
                          const std::vector<std::filesystem::path>& allowed_roots);

// Expands and confines a package-relative or `${ENV}/sub` entry.
// When `is_root_package == false`, `${ENV}` interpolation is rejected (dependencies stay
// strictly package-confined).
std::optional<std::filesystem::path>
resolve_interop_path(const std::filesystem::path& package_root, std::string_view entry,
                     bool is_root_package, std::string& error,
                     std::filesystem::path* out_env_root = nullptr);

// Validates a library stem (`[c-interop].libs` or `-l<stem>`). Rejects empty, '-', ':', '/', '\\'.
bool valid_link_lib_name(std::string_view name);

// Spawns `pkg-config` directly (argv-only, no shell) with `--` separator, allowlisting only
// `-I`, `-isystem`, `-D`, `-l`, and `-L` flags. Refuses specs when `is_root_package == false`.
std::optional<ResolvedPkgConfig> resolve_pkg_config(const std::vector<std::string>& specs,
                                                    bool is_root_package,
                                                    std::string_view pkg_config_bin,
                                                    unsigned timeout_ms, std::string& error);

// Parses raw `pkg-config --cflags --libs` output directly (exposed for unit testing & reuse).
std::optional<ResolvedPkgConfig> parse_pkg_config_flags(std::string_view stdout_text,
                                                        std::string& error);

} // namespace crux::bind_c

#endif  // AGNI_SRC_FFI_C_INTEROP_CONFIG_H_
