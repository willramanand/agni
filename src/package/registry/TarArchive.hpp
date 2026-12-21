#ifndef AGNI_SRC_PACKAGE_REGISTRY_TAR_ARCHIVE_HPP_
#define AGNI_SRC_PACKAGE_REGISTRY_TAR_ARCHIVE_HPP_

#include "package/Error.hpp"
#include "registry_source.hpp"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::project::registry_internal {

// ---------- Path Security & Tar Rules (§4.2 & §5.3) ----------

bool is_windows_reserved_stem(std::string_view seg);
bool valid_utf8(std::string_view s);
[[nodiscard]] std::expected<std::string, Error> validate_archive_relpath(std::string_view raw,
                                                                         bool is_dir);
[[nodiscard]] std::expected<uint64_t, Error> parse_tar_octal(const uint8_t* p, size_t n);
bool all_zero_512(const uint8_t* p);
std::string read_tar_cstr(const uint8_t* p, size_t n);
void write_tar_octal(uint8_t* dst, size_t width, uint64_t val);
void append_tar_header(std::vector<uint8_t>& tar, std::string_view name, std::string_view prefix,
                       uint8_t typeflag, uint64_t size);
[[nodiscard]] std::expected<void, Error> parse_pax_overrides(const uint8_t* buf, size_t len,
                                                             std::optional<std::string>& out_path,
                                                             std::optional<uint64_t>& out_size);

// ---------- Gitignore & Publish File Discovery ----------

bool glob_match(std::string_view pat, std::string_view str);

struct GitignoreRule {
    bool negate = false;
    bool dir_only = false;
    bool anchored = false;
    std::string pattern;
};

std::vector<GitignoreRule> load_gitignore(const std::filesystem::path& root);
bool gitignored_by(const std::vector<GitignoreRule>& rules, std::string_view rel_path,
                   std::string_view base_name, bool is_dir);
bool builtin_excluded_entry(std::string_view rel_path, std::string_view base_name, bool is_dir);

// ---------- Tar Pack / Unpack Helpers ----------

[[nodiscard]] std::expected<void, Error> unpack_tar_gz_verified(
    const std::vector<uint8_t>& bytes, const std::filesystem::path& staging_dir);
[[nodiscard]] std::expected<PackedArchive, Error> pack_tar_gz_deterministic(
    const std::filesystem::path& package_root);

} // namespace Agni::project::registry_internal

#endif // AGNI_SRC_PACKAGE_REGISTRY_TAR_ARCHIVE_HPP_
