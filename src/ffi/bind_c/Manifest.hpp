// `agni bind-c` manifest (R6a.9c): `<stem>.bind-c.toml`, written beside the
// generated `.agni`. It records what was bound (origin, linkage, convention,
// size / align / offsets, nullability, ownership unknown), every skipped
// declaration with its reason, and the cache key inputs. Read back as untrusted
// input (checked in, copied, tampered): size, counts and strings are bounded,
// paths are relative and confined, an unknown schema_version is refused.
#pragma once

#include <compare>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/CInteropConfig.hpp"

namespace Agni::BindC
{
constexpr long long k_ManifestSchemaVersion = 1;
// Bumped whenever the generated text or manifest for the same input can change.
// 3: H9.3a SAL contracts; 4: RF1.m u64 constants / `const (T*)*`, RF1.e
// anonymous members; 5: RF2.b2 clang / gcc vector types -> Simd aliases; 6:
// RF2.d.4 anonymous-member taint (F-029), inherited `[[status]]` (D-C386); 7:
// H9.3d COM servers (`XImpl`, `X.implement`, D-C398); 8: QI answers listed
// bases only (`--com-implement X:Base`, D-C399), argN fallback spelling; 9:
// NC.1 `--strip-prefix` emits `@link::name` for prefixed vendored C symbols 10:
// variadic skip reasons and COM documentation use public terminology.
constexpr long long k_GeneratorVersion = 10;
constexpr size_t k_ManifestMaxBytes = size_t{16} * 1024 * 1024;
// Per array ([[input]], [[skipped]]); far above any real SDK closure / skip
// list.
constexpr size_t k_ManifestMaxEntries = size_t{1} << 20U;
constexpr size_t k_ManifestMaxString = 4096;
constexpr long long k_ManifestMaxRoot = 65535;
// Bound on one header read for the cache / lock digests (the parse itself is
// clang's).
constexpr size_t k_HeaderMaxBytes = size_t{256} * 1024 * 1024;

// One header the parse opened: `path` relative to include root `root` (0 = the
// header's directory, then each --include in order, then the sysroot), `digest`
// = BLAKE3 of its bytes.
struct ManifestInput
{
    size_t m_Root = 0;
    std::string m_Path;
    std::string m_Digest;
};
// One header lookup directive (`#include`, `#include_next`, `__has_include`,
// `__has_include_next`) whose outcome can change when a file appears in a
// higher-priority search root or the includer's directory without editing any
// already-opened header.
struct ManifestLookup
{
    bool m_Angled = false;
    bool m_Next = false;
    bool m_Resolved = false;
    bool m_ResolvedIncluder = false;
    size_t m_ResolvedRoot = 0;
    size_t m_IncluderRoot = 0;
    std::string m_IncluderDir; // "" or SafeRelativePath
    std::string m_Path;        // SafeRelativePath
    auto operator==(const ManifestLookup&) const -> bool = default;
    auto operator<=>(const ManifestLookup&) const = default;
};
struct ManifestSkip
{
    std::string m_Kind;
    std::string m_Name;
    std::string m_Reason;
};
// The fields a cache check and the skip report replay need; items are not read
// back.
struct Manifest
{
    long long m_Generator = 0; // 0 = absent
    std::string m_Target;
    std::string m_Module;
    std::string m_Key;
    // CI.1: bind-c options digest (absent in older manifests = ""); a vendored
    // table compares it with its current [c-import] config.
    std::string m_Options;
    std::string m_Output;
    bool m_LookupsComplete = false;
    std::vector<ManifestInput> m_Inputs;
    std::vector<ManifestLookup> m_Lookups;
    std::vector<ManifestSkip> m_Skipped;
};

// `dir/stem.bind-c.toml` for output `dir/stem.agni`.
auto ManifestPath(const std::filesystem::path& out) -> std::filesystem::path;
// nullopt with `error` naming the first problem (never echoes file bytes).
auto ReadManifest(const std::filesystem::path& path, std::string& error) -> std::optional<Manifest>;
auto ParseManifest(std::string_view text, std::string& error) -> std::optional<Manifest>;
// TOML basic string literal (quotes, backslash and control escapes).
auto TomlQuote(std::string_view text) -> std::string;
// 64 lower-case hex digits (a BLAKE3 digest).
auto HexDigest(std::string_view text) -> bool;
// BLAKE3 hex of `bytes` with every CRLF read as LF: a header or vendored output
// checks out as CRLF on Windows (core.autocrlf) and LF on Linux; a lock row /
// cache digest must not tell them apart.
auto TextDigest(std::string_view bytes) -> std::string;
// Non-empty printable ASCII path of `/`-separated components, none empty, `.`
// or `..`; no leading `/`, no backslash, no drive colon.
auto SafeRelativePath(std::string_view path) -> bool;

// Scans C header text for literal `#include`, `#include_next`, `__has_include`,
// and `__has_include_next` directives (skipping C comments and non-directive
// string/char literals). Returns false if a non-literal/computed include
// directive or unsafe path is encountered (caller marks lookups incomplete for
// conservative cache invalidation).
auto CollectHeaderLookups(std::string_view headerText, size_t includerRoot, std::string_view includerRelPath,
                          const std::vector<std::filesystem::path>& roots, std::vector<ManifestLookup>& outLookups)
    -> bool;

// Returns true when any recorded lookup may now resolve differently (a missing
// header appeared or a higher-priority root / includer directory gained a
// candidate).
auto LookupsMayHaveChanged(const Manifest& manifest, const std::vector<std::filesystem::path>& roots) -> bool;

// Formats `lookups_complete` and `[[lookup]]` TOML fragments. Omits them when
// `rootCount <= 1 && lookups.empty() && complete` so single-root golden
// manifests remain byte-identical.
auto FormatManifestLookups(const std::vector<ManifestLookup>& lookups, bool complete, size_t rootCount) -> std::string;

// Target-aware pkg-config resolution. For foreign targets (triple != host),
// refuses host pkg-config unless BOTH PKG_CONFIG_SYSROOT_DIR and PKG_CONFIG_LIBDIR
// are explicitly set to existing absolute directories (and match `sysroot` when
// supplied), and audits every returned -I/-isystem/-L path to remain confined
// under those isolated target roots.
auto ResolvePkgConfigForTarget(const std::vector<std::string>& specs, bool isRootPackage, std::string_view pkgConfigBin,
                               unsigned timeoutMs, std::string_view targetTriple,
                               const std::optional<std::filesystem::path>& sysroot, std::string& error)
    -> std::optional<ResolvedPkgConfig>;

// Validates `sysroot` directory and, when `target-sdk.json` is present inside
// or beside `sysroot`, verifies its `profile` and `triple` match `targetProfile`
// / `targetTriple`. Returns canonical sysroot path and optional identity digest
// (empty string when no target-sdk.json is present).
auto ValidateSysrootConsistency(const std::filesystem::path& sysroot, std::string_view targetProfile,
                                std::string_view targetTriple, std::string& outSdkDigest, std::string& error)
    -> std::optional<std::filesystem::path>;
} // namespace Agni::BindC
