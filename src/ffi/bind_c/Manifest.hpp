// `agni bind-c` manifest (R6a.9c): `<stem>.bind-c.toml`, written beside the
// generated `.agni`. It records what was bound (origin, linkage, convention,
// size / align / offsets, nullability, ownership unknown), every skipped
// declaration with its reason, and the cache key inputs. Read back as untrusted
// input (checked in, copied, tampered): size, counts and strings are bounded,
// paths are relative and confined, an unknown schema_version is refused.
#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    std::vector<ManifestInput> m_Inputs;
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
} // namespace Agni::BindC
