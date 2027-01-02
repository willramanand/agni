#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Agni
{

struct BoundedRead
{
    enum class Status
    {
        Ok,
        TooLarge,
        NotRegular,
        Unreadable,
        Outside,
        HardLink
    };
    Status m_Status = Status::Unreadable;
    std::string m_Text;
};
// Reads a regular file of at most `limit` bytes. The type is checked before and
// after opening (no FIFOs, devices or directories) and at most limit + 1 bytes
// are ever read, so neither a huge nor a growing/swapped file can force an
// unbounded allocation.
auto ReadBounded(const std::filesystem::path& path, size_t limit) -> BoundedRead;
// P2 b3: what std::filesystem::equivalent compares, from one open (Windows:
// volume serial + file id; POSIX: st_dev + st_ino of the followed path);
// nothing when it cannot be read. Two identities are equal exactly when
// equivalent() of their paths is true.
struct FileIdentity
{
    uint64_t m_Volume = 0;
    std::array<unsigned char, 16> m_Id{};
    auto operator==(const FileIdentity&) const -> bool = default;
};
auto GetFileIdentity(const std::filesystem::path& path) -> std::optional<FileIdentity>;
// HX1.7 (L1346 / L1348): ReadBounded of a file checked to lie under the
// canonical `root`, re-checked on the opened handle: its final path
// (GetFinalPathNameByHandle, /proc/self/fd, F_GETPATH; unreadable = refused)
// must still be under `root` (kOutside: a component swapped for a link /
// junction after the caller's check, or a final-component link), and it must
// have exactly one name (kHardLink: a second name can sit outside the root).
auto ReadBoundedConfined(const std::filesystem::path& path, size_t limit, const std::filesystem::path& root)
    -> BoundedRead;
// Test seam (HX1.7): when the environment variable `name` holds `A|B`, renames
// A to `A.gone` and B onto A, once per process: replays a link swapped in
// between a path check and its use.
void InternalRaceHook(const char* name);
// ReadBounded with a default limit that only guards against pathological inputs
// (cache records, build products, manifests).
[[nodiscard]]
auto TryReadWholeFile(const std::filesystem::path& path, size_t limit = size_t{256} * 1024 * 1024)
    -> std::expected<std::string, std::string>;
auto SamePath(const std::filesystem::path& a, const std::filesystem::path& b) -> bool;
[[nodiscard]]
auto TryWriteWholeFile(const std::filesystem::path& path, std::string_view text) -> std::expected<void, std::string>;
// Writes a sibling staging file and renames it over `path`: readers see old or
// new, never partial.
[[nodiscard]]
auto TryReplaceFileContents(const std::filesystem::path& path, const std::string& text)
    -> std::expected<void, std::string>;
// Renames a fully written staging file over `destination` (same
// directory/volume).
[[nodiscard]]
auto TryPublishFile(const std::filesystem::path& staged, const std::filesystem::path& destination)
    -> std::expected<void, std::string>;
// Creates `staged` exclusively (never following a link: a leftover
// non-directory entry is unlinked first, anything that reappears fails closed),
// writes `text`, and on POSIX copies the permission bits of `like` when it is a
// regular file. A failed write removes `staged`.
[[nodiscard]]
auto TryStageFile(const std::filesystem::path& staged, const std::string& text, const std::filesystem::path& like)
    -> std::expected<void, std::string>;
// Best-effort removal of a directory tree (cleanup paths): on failure prints a
// warning naming the path and the reason to stderr and returns false instead of
// throwing.
auto RemoveTreeOrWarn(const std::filesystem::path& path) -> bool;
// Refuses (naming the entry and `what`) a tool-managed
// directory reached through a link: each existing entry from `base / <first
// component of relative>` down to `base / relative` must not be a symlink or a
// Windows name-surrogate reparse point (junction, mount point, symlink). `base`
// itself is trusted and never inspected (empty = the working directory); the
// walk stops at the first missing entry, since the caller creates the rest as
// real directories. Guards build-tree paths inside a possibly untrusted
// checkout
// (`.agni/compiler/...`, `.agni/build/...`) before anything is removed, written
// or read there.
[[nodiscard]]
auto TryRequireNoLinks(const std::filesystem::path& base, const std::filesystem::path& relative, std::string_view what)
    -> std::expected<void, std::string>;

// Lossless UTF-8 <-> std::filesystem::path conversions (avoids locale-dependent
// ANSI codepage corruption on Windows when paths contain non-ASCII characters).
[[nodiscard]]
inline auto PathToUtf8(const std::filesystem::path& path) -> std::string
{
    const std::u8string k_U8 = path.u8string();
    std::string out;
    out.reserve(k_U8.size());
    for (const char8_t k_Ch : k_U8)
    {
        out.push_back(static_cast<char>(k_Ch));
    }
    return out;
}

[[nodiscard]]
inline auto Utf8ToPath(std::string_view utf8) -> std::filesystem::path
{
    std::u8string u8;
    u8.reserve(utf8.size());
    for (const char k_Ch : utf8)
    {
        u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(k_Ch)));
    }
    return std::filesystem::path(u8);
}

} // namespace Agni
