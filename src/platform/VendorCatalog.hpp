#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace Agni
{

// Vendored C archives (history.md#vendored-c step 6, D-C32). Installed layout,
// written by `scripts/vendor_c.py stage`: `<vendor_root>/<lib>/` holds the
// archives, `ARCHIVES` (their link order, one file name per line), `DEPS`
// (vendored libraries this one calls, one per line) and `NOTICE.txt`. The
// toolchain's vendor root is `<prefix>/lib/agni/vendor`
// (bin/../lib/agni/vendor).
struct VendorLink
{
    std::vector<std::string> m_Libs;               // closure of `needed`, link order, each once
    std::vector<std::filesystem::path> m_Archives; // every lib's ARCHIVES, in that order
    std::string m_Error;                           // non-empty: unknown lib, bad name, cycle, I/O
};
// `needed` = the `links = [...]` names of the used std modules (any order,
// duplicates allowed). A library comes before every library it depends on (an
// archive resolves only earlier references: curl before nghttp2 / c-ares /
// aws-lc), each archive once. Empty `needed` -> empty result and no file
// access, so a program without vendored code links byte-identically.
auto VendorLinkInputs(const std::vector<std::string>& needed, const std::filesystem::path& vendorRoot) -> VendorLink;
// Target-qualified variant: resolves `<vendorRoot>/<targetProfile>/<lib>` when present,
// refuses untagged flat host archives for foreign targets, and checks `TARGET` metadata
// when present so x64 archives are never reused by basename for ARM64.
auto VendorLinkInputs(const std::vector<std::string>& needed, const std::filesystem::path& vendorRoot,
                      std::string_view targetProfile) -> VendorLink;
// Authoritative SDK vendor mode (V07): NEVER falls back to any host vendor catalog.
// Requires `TARGET` metadata matching `targetProfile` (plus `expectedTriple` / `expectedAbi`
// when provided), rejects thin archives / nested archives / wrong-format / wrong-machine
// objects / MSVC `/DEFAULTLIB:` directives copied into GNU/UCRT directories, enforces ordered
// `ARCHIVES`, `DEPS`, and non-empty `NOTICE.txt`, and reports `providerIdentity` on failure.
[[nodiscard]]
auto VendorLinkInputsStrict(const std::vector<std::string>& needed, const std::filesystem::path& sdkVendorRoot,
                            std::string_view targetProfile, std::string_view expectedTriple = {},
                            std::string_view expectedAbi = {}, std::string_view providerIdentity = "sdk")
    -> VendorLink;
// `bin/../lib/agni/vendor` for a compiler at `compiler`.
auto VendorRootFor(const std::filesystem::path& compiler) -> std::filesystem::path;
// `bin/../lib/agni/vendor/<targetProfile>` for a compiler at `compiler`.
auto VendorRootFor(const std::filesystem::path& compiler, std::string_view targetProfile) -> std::filesystem::path;
// The toolchain's vendor root (VendorRootFor the running compiler); test-only
// AGNI_INTERNAL_VENDOR_ROOT=<dir> replaces it (fake installed trees).
[[nodiscard]]
auto TryVendorRoot() -> std::expected<std::filesystem::path, std::string>;
// Target-qualified vendor root lookup: prefers `<root>/<targetProfile>` when present;
// never falls back to an untagged flat host root for a foreign target.
[[nodiscard]]
auto TryVendorRoot(std::string_view targetProfile) -> std::expected<std::filesystem::path, std::string>;

} // namespace Agni
