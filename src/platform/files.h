#ifndef AGNI_SRC_PLATFORM_FILES_H_
#define AGNI_SRC_PLATFORM_FILES_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace crux {

struct BoundedRead {
  enum Status {
    kOk,
    kTooLarge,
    kNotRegular,
    kUnreadable,
    kOutside,
    kHardLink
  } status = kUnreadable;
  std::string text;
};
// Reads a regular file of at most `limit` bytes. The type is checked before and
// after opening (no FIFOs, devices or directories) and at most limit + 1 bytes
// are ever read, so neither a huge nor a growing/swapped file can force an
// unbounded allocation.
BoundedRead ReadBounded(const std::filesystem::path& path, size_t limit);
// P2 b3: what std::filesystem::equivalent compares, from one open (Windows:
// volume serial + file id; POSIX: st_dev + st_ino of the followed path);
// nothing when it cannot be read. Two identities are equal exactly when
// equivalent() of their paths is true.
struct FileIdentity {
  uint64_t volume = 0;
  std::array<unsigned char, 16> id{};
  bool operator==(const FileIdentity&) const = default;
};
std::optional<FileIdentity> GetFileIdentity(const std::filesystem::path& path);
// HX1.7 (L1346 / L1348): ReadBounded of a file checked to lie under the
// canonical `root`, re-checked on the opened handle: its final path
// (GetFinalPathNameByHandle, /proc/self/fd, F_GETPATH; unreadable = refused)
// must still be under `root` (kOutside: a component swapped for a link /
// junction after the caller's check, or a final-component link), and it must
// have exactly one name (kHardLink: a second name can sit outside the root).
BoundedRead ReadBoundedConfined(const std::filesystem::path& path, size_t limit,
                                const std::filesystem::path& root);
// Test seam (HX1.7): when the environment variable `name` holds `A|B`, renames
// A to `A.gone` and B onto A, once per process: replays a link swapped in
// between a path check and its use.
void InternalRaceHook(const char* name);
// ReadBounded with a default limit that only guards against pathological inputs
// (cache records, build products, manifests).
[[nodiscard]] std::expected<std::string, std::string> TryReadWholeFile(
    const std::filesystem::path& path,
    size_t limit = size_t{256} * 1024 * 1024);
// Wave R6: remove once callers use Try*
std::string ReadWholeFile(const std::filesystem::path& path,
                          size_t limit = size_t{256} * 1024 * 1024);
bool SamePath(const std::filesystem::path& a, const std::filesystem::path& b);
[[nodiscard]] std::expected<void, std::string> TryWriteWholeFile(
    const std::filesystem::path& path, std::string_view text);
// Wave R6: remove once callers use Try*
void WriteWholeFile(const std::filesystem::path& path, std::string_view text);
// Writes a sibling staging file and renames it over `path`: readers see old or
// new, never partial.
[[nodiscard]] std::expected<void, std::string> TryReplaceFileContents(
    const std::filesystem::path& path, const std::string& text);
// Wave R6: remove once callers use Try*
void ReplaceFileContents(const std::filesystem::path& path,
                         const std::string& text);
// Renames a fully written staging file over `destination` (same
// directory/volume).
[[nodiscard]] std::expected<void, std::string> TryPublishFile(
    const std::filesystem::path& staged,
    const std::filesystem::path& destination);
// Wave R6: remove once callers use Try*
void PublishFile(const std::filesystem::path& staged,
                 const std::filesystem::path& destination);
// Creates `staged` exclusively (never following a link: a leftover
// non-directory entry is unlinked first, anything that reappears fails closed),
// writes `text`, and on POSIX copies the permission bits of `like` when it is a
// regular file. A failed write removes `staged`.
[[nodiscard]] std::expected<void, std::string> TryStageFile(
    const std::filesystem::path& staged, const std::string& text,
    const std::filesystem::path& like);
// Wave R6: remove once callers use Try*
void StageFile(const std::filesystem::path& staged, const std::string& text,
               const std::filesystem::path& like);
// Best-effort removal of a directory tree (cleanup paths): on failure prints a
// warning naming the path and the reason to stderr and returns false instead of
// throwing.
bool RemoveTreeOrWarn(const std::filesystem::path& path);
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
[[nodiscard]] std::expected<void, std::string> TryRequireNoLinks(
    const std::filesystem::path& base, const std::filesystem::path& relative,
    std::string_view what);
// Wave R6: remove once callers use Try*
void RequireNoLinks(const std::filesystem::path& base,
                    const std::filesystem::path& relative,
                    std::string_view what);

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_FILES_H_
