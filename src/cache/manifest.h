#ifndef AGNI_SRC_CACHE_MANIFEST_H_
#define AGNI_SRC_CACHE_MANIFEST_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"

namespace Agni {

// Per-CGU build cache (fast-builds P1c 14b, D40 / D41). One object per CGU in a
// store shared by every cache slot, `<cache root>/objects/<key hex>.o`, and one
// manifest per slot (per output) that maps CGU keys to the keyed digest and
// size of the object built for them, plus a record of the executable last
// linked from them. The cache directory may sit in an untrusted checkout: keys,
// digests and the manifest MAC are keyed by the per-user secret
// (cache/key_file.h), the manifest is bounded and parsed strictly, and every
// reused object is re-hashed before it is linked.

// Read bounds (untrusted input): CGU entries, recorded object size, manifest
// bytes. 2^20 CGUs = one per module of a million-module program (a
// representation limit, not a project cap); a build of more CGUs writes no
// manifest. The entry ceiling D60 retention keeps is 100000.
constexpr size_t kManifestEntryLimit = size_t{1} << 20;
constexpr size_t kManifestRetentionCeiling = 100000;
constexpr uint64_t kObjectSizeLimit = uint64_t{1} << 40;
// Bytes a manifest of `entries` entries can take: header + mac line + `entries`
// longest `cgu` lines ("cgu " + 64 + ' ' + 64 + ' ' + 13 digits + '\n' = 148) +
// the exe line.
constexpr size_t ManifestSizeBound(size_t entries) {
  return 20 + 69 + entries * 148 + 69;
}
// D61: entries a build of `cgus` CGUs reads from its slot's manifest: a
// manifest written for at most twice as many CGUs, or with the retention
// ceiling (14.8 MB, under 16 MiB), whichever is more; never above
// manifest_entry_limit. A planted manifest in a checkout so costs at most ~16
// MiB of reading for any program of <= 100000 CGUs and stays proportional to
// the program above that; a larger manifest (the program shrank by more than
// half) is a full miss and rewrite.
constexpr size_t ManifestReadEntries(size_t cgus) {
  const size_t wanted =
      cgus > kManifestEntryLimit / 2 ? kManifestEntryLimit : 2 * cgus;
  const size_t floor =
      wanted > kManifestRetentionCeiling ? wanted : kManifestRetentionCeiling;
  return floor < kManifestEntryLimit ? floor : kManifestEntryLimit;
}

// P2 a4 (D-P2.31) copy records, one file per slot (`<slot>/copies`) beside the
// manifest:
//   "crux-cgu-copies 1\n" "mac <hex64>\n" ("base <hex64> <count>\n" ("fn
//   <name>\n"){count})*
// MAC = keyed BLAKE3 of "crux-cgu-copies-mac-1\n" + the bytes after the mac
// line, checked in constant time before any parsing. Per record: a cgu_keys key
// (hex lower case, bases distinct) and `count` (decimal, no leading zero) link
// names, strictly ascending, non-empty, without
// '\n'. A record only steers which copy_key a build tries: a forged or stale
// one can only miss.
struct CopyRecord {
  Digest base{};
  std::vector<std::string> callees;
};
// Bytes a copies file of a build of `cgus` CGUs may take: 64 KiB per CGU, at
// least 16 MiB.
size_t CopiesSizeBound(size_t cgus);
std::string FormatCopies(const Digest& secret,
                         const std::vector<CopyRecord>& records);
// The records a build writes: `current` (this build's), then `previous` ones
// whose base is not current while the count stays within
// manifest_retention(cgus) and the text within copies_size_bound(cgus); nothing
// when `current` alone is over the bound.
std::optional<std::vector<CopyRecord>> NextCopies(
    const std::vector<CopyRecord>& current,
    const std::vector<CopyRecord>* previous, size_t cgus);
// The records `bytes` hold, or nothing when they are not exactly a copies file
// MAC'd under `secret` of at most `max_bytes` bytes. Never throws on content.
std::optional<std::vector<CopyRecord>> ParseCopies(const Digest& secret,
                                                   std::string_view bytes,
                                                   size_t max_bytes);
// parse_copies of a regular file read with read_bounded(max_bytes); a missing,
// oversized, non-regular or unreadable file is nothing.
std::optional<std::vector<CopyRecord>> ReadCopies(
    const Digest& secret, const std::filesystem::path& file, size_t max_bytes);

// D40 manifest, one per slot:
//   "crux-cgu-manifest 4\n" "mac <hex64>\n" ("cgu <key hex64> <digest hex64>
//   <size>\n")* "exe <hex64>\n"
// MAC = keyed BLAKE3 of "crux-cgu-manifest-mac-1\n" + the bytes after the mac
// line. Hex is lower case, 64 digits; size is decimal without leading zeros, <=
// object_size_limit; at most manifest_entry_limit entries, keys distinct.
struct ManifestEntry {
  Digest key{}, digest{};
  uint64_t size = 0;
};
struct Manifest {
  std::vector<ManifestEntry> cgus;
  Digest executable{};
};
// Nothing when `manifest` holds more than manifest_entry_limit entries:
// parse_manifest would refuse what it wrote, so the caller skips the write (and
// says so).
std::optional<std::string> FormatManifest(const Digest& secret,
                                          const Manifest& manifest);
// D60: how many entries a slot's manifest keeps for a build of `cgus` CGUs: 4 x
// cgus, at least 4096, at most manifest_retention_ceiling (a manifest then
// holds max(CGUs, retention) entries).
size_t ManifestRetention(size_t cgus);
// The manifest a build writes: `current` (this build's CGUs, CGU order), then
// the entries of `previous` (most recent first) whose keys are not current,
// while the count stays within manifest_retention. Earlier entries let a
// reverted edit reuse its old objects; each is still verified against the store
// before reuse.
Manifest NextManifest(const std::vector<ManifestEntry>& current,
                      const Digest& executable, const Manifest* previous);
// The manifest `bytes` hold, or nothing when they are not exactly a manifest
// MAC'd under `secret` (size <= manifest_size_bound(max_entries), MAC checked
// in constant time before any parsing, grammar, <= max_entries entries,
// duplicate keys). Never throws on content.
std::optional<Manifest> ParseManifest(const Digest& secret,
                                      std::string_view bytes,
                                      size_t max_entries = kManifestEntryLimit);
// parse_manifest of a regular file read with
// read_bounded(manifest_size_bound(max_entries)); a missing, oversized,
// non-regular or unreadable file is nothing. The driver passes
// manifest_read_entries(CGUs) (D61).
std::optional<Manifest> ReadManifest(const Digest& secret,
                                     const std::filesystem::path& file,
                                     size_t max_entries);

}  // namespace Agni

#endif  // AGNI_SRC_CACHE_MANIFEST_H_
