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

namespace Agni::Project::RegistryInternal
{

// ---------- Path Security & Tar Rules (§4.2 & §5.3) ----------

auto IsWindowsReservedStem(std::string_view seg) -> bool;
auto ValidUtf8(std::string_view s) -> bool;
[[nodiscard]]
auto ValidateArchiveRelpath(std::string_view raw, bool isDir) -> std::expected<std::string, Error>;
[[nodiscard]]
auto ParseTarOctal(const uint8_t* p, size_t n) -> std::expected<uint64_t, Error>;
auto AllZero512(const uint8_t* p) -> bool;
auto ReadTarCstr(const uint8_t* p, size_t n) -> std::string;
void WriteTarOctal(uint8_t* dst, size_t width, uint64_t val);
void AppendTarHeader(std::vector<uint8_t>& tar, std::string_view name, std::string_view prefix, uint8_t typeflag,
                     uint64_t size);
[[nodiscard]]
auto ParsePaxOverrides(const uint8_t* buf, size_t len, std::optional<std::string>& outPath,
                       std::optional<uint64_t>& outSize) -> std::expected<void, Error>;

// ---------- Gitignore & Publish File Discovery ----------

auto GlobMatch(std::string_view pat, std::string_view str) -> bool;

struct GitignoreRule
{
    bool m_Negate = false;
    bool m_DirOnly = false;
    bool m_Anchored = false;
    std::string m_Pattern;
};

auto LoadGitignore(const std::filesystem::path& root) -> std::vector<GitignoreRule>;
auto GitignoredBy(const std::vector<GitignoreRule>& rules, std::string_view relPath, std::string_view baseName,
                  bool isDir) -> bool;
auto BuiltinExcludedEntry(std::string_view relPath, std::string_view baseName, bool isDir) -> bool;

// ---------- Tar Pack / Unpack Helpers ----------

[[nodiscard]]
auto UnpackTarGzVerified(const std::vector<uint8_t>& bytes, const std::filesystem::path& stagingDir)
    -> std::expected<void, Error>;
[[nodiscard]]
auto PackTarGzDeterministic(const std::filesystem::path& packageRoot) -> std::expected<PackedArchive, Error>;

} // namespace Agni::Project::RegistryInternal

#endif // AGNI_SRC_PACKAGE_REGISTRY_TAR_ARCHIVE_HPP_
