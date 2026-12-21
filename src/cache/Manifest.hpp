#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"

namespace Agni
{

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
constexpr size_t k_ManifestEntryLimit = size_t{1} << 20U;
constexpr size_t k_ManifestRetentionCeiling = 100000;
constexpr uint64_t k_ObjectSizeLimit = uint64_t{1} << 40U;
// Bytes a manifest of `entries` entries can take: header + mac line + `entries`
// longest `cgu` lines ("cgu " + 64 + ' ' + 64 + ' ' + 13 digits + '\n' = 148) +
// the exe line.
constexpr auto ManifestSizeBound(size_t entries) -> size_t
{
    return 20 + 69 + entries * 148 + 69;
}
// D61: entries a build of `cgus` CGUs reads from its slot's manifest: a
// manifest written for at most twice as many CGUs, or with the retention
// ceiling (14.8 MB, under 16 MiB), whichever is more; never above
// manifest_entry_limit. A planted manifest in a checkout so costs at most ~16
// MiB of reading for any program of <= 100000 CGUs and stays proportional to
// the program above that; a larger manifest (the program shrank by more than
// half) is a full miss and rewrite.
constexpr auto ManifestReadEntries(size_t cgus) -> size_t
{
    const size_t k_Wanted = cgus > k_ManifestEntryLimit / 2 ? k_ManifestEntryLimit : 2 * cgus;
    const size_t k_Floor = k_Wanted > k_ManifestRetentionCeiling ? k_Wanted : k_ManifestRetentionCeiling;
    return k_Floor < k_ManifestEntryLimit ? k_Floor : k_ManifestEntryLimit;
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
struct CopyRecord
{
    Digest m_Base{};
    std::vector<std::string> m_Callees;
};
// Bytes a copies file of a build of `cgus` CGUs may take: 64 KiB per CGU, at
// least 16 MiB.
auto CopiesSizeBound(size_t cgus) -> size_t;
auto FormatCopies(const Digest& secret, const std::vector<CopyRecord>& records) -> std::string;
// The records a build writes: `current` (this build's), then `previous` ones
// whose base is not current while the count stays within
// manifest_retention(cgus) and the text within copies_size_bound(cgus); nothing
// when `current` alone is over the bound.
auto NextCopies(const std::vector<CopyRecord>& current, const std::vector<CopyRecord>* previous, size_t cgus)
    -> std::optional<std::vector<CopyRecord>>;
// The records `bytes` hold, or nothing when they are not exactly a copies file
// MAC'd under `secret` of at most `max_bytes` bytes. Never throws on content.
auto ParseCopies(const Digest& secret, std::string_view bytes, size_t maxBytes)
    -> std::optional<std::vector<CopyRecord>>;
// parse_copies of a regular file read with read_bounded(max_bytes); a missing,
// oversized, non-regular or unreadable file is nothing.
auto ReadCopies(const Digest& secret, const std::filesystem::path& file, size_t maxBytes)
    -> std::optional<std::vector<CopyRecord>>;

// D40 manifest, one per slot:
//   "crux-cgu-manifest 4\n" "mac <hex64>\n" ("cgu <key hex64> <digest hex64>
//   <size>\n")* "exe <hex64>\n"
// MAC = keyed BLAKE3 of "crux-cgu-manifest-mac-1\n" + the bytes after the mac
// line. Hex is lower case, 64 digits; size is decimal without leading zeros, <=
// object_size_limit; at most manifest_entry_limit entries, keys distinct.
struct ManifestEntry
{
    Digest m_Key{}, m_Digest{};
    uint64_t m_Size = 0;
};
struct Manifest
{
    std::vector<ManifestEntry> m_Cgus;
    Digest m_Executable{};
};
// Nothing when `manifest` holds more than manifest_entry_limit entries:
// parse_manifest would refuse what it wrote, so the caller skips the write (and
// says so).
auto FormatManifest(const Digest& secret, const Manifest& manifest) -> std::optional<std::string>;
// D60: how many entries a slot's manifest keeps for a build of `cgus` CGUs: 4 x
// cgus, at least 4096, at most manifest_retention_ceiling (a manifest then
// holds max(CGUs, retention) entries).
auto ManifestRetention(size_t cgus) -> size_t;
// The manifest a build writes: `current` (this build's CGUs, CGU order), then
// the entries of `previous` (most recent first) whose keys are not current,
// while the count stays within manifest_retention. Earlier entries let a
// reverted edit reuse its old objects; each is still verified against the store
// before reuse.
auto NextManifest(const std::vector<ManifestEntry>& current, const Digest& executable, const Manifest* previous)
    -> Manifest;
// The manifest `bytes` hold, or nothing when they are not exactly a manifest
// MAC'd under `secret` (size <= manifest_size_bound(max_entries), MAC checked
// in constant time before any parsing, grammar, <= max_entries entries,
// duplicate keys). Never throws on content.
auto ParseManifest(const Digest& secret, std::string_view bytes, size_t maxEntries = k_ManifestEntryLimit)
    -> std::optional<Manifest>;
// parse_manifest of a regular file read with
// read_bounded(manifest_size_bound(max_entries)); a missing, oversized,
// non-regular or unreadable file is nothing. The driver passes
// manifest_read_entries(CGUs) (D61).
auto ReadManifest(const Digest& secret, const std::filesystem::path& file, size_t maxEntries)
    -> std::optional<Manifest>;

} // namespace Agni
