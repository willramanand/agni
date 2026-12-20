#ifndef AGNI_SRC_PLATFORM_VENDOR_CATALOG_H_
#define AGNI_SRC_PLATFORM_VENDOR_CATALOG_H_

#include <expected>
#include <filesystem>
#include <string>
#include <vector>

namespace crux {

// Vendored C archives (history.md#vendored-c step 6, D-C32). Installed layout,
// written by `scripts/vendor_c.py stage`: `<vendor_root>/<lib>/` holds the
// archives, `ARCHIVES` (their link order, one file name per line), `DEPS`
// (vendored libraries this one calls, one per line) and `NOTICE.txt`. The
// toolchain's vendor root is `<prefix>/lib/agni/vendor`
// (bin/../lib/agni/vendor).
struct VendorLink {
  std::vector<std::string> libs;  // closure of `needed`, link order, each once
  std::vector<std::filesystem::path>
      archives;       // every lib's ARCHIVES, in that order
  std::string error;  // non-empty: unknown lib, bad name, cycle, I/O
};
// `needed` = the `links = [...]` names of the used std modules (any order,
// duplicates allowed). A library comes before every library it depends on (an
// archive resolves only earlier references: curl before nghttp2 / c-ares /
// aws-lc), each archive once. Empty `needed` -> empty result and no file
// access, so a program without vendored code links byte-identically.
VendorLink VendorLinkInputs(const std::vector<std::string>& needed,
                            const std::filesystem::path& vendor_root);
// `bin/../lib/agni/vendor` for a compiler at `compiler`.
std::filesystem::path VendorRootFor(const std::filesystem::path& compiler);
// The toolchain's vendor root (VendorRootFor the running compiler); test-only
// AGNI_INTERNAL_VENDOR_ROOT=<dir> replaces it (fake installed trees).
[[nodiscard]] std::expected<std::filesystem::path, std::string> TryVendorRoot();
// Wave R6: remove once callers use Try*
std::filesystem::path VendorRoot();

}  // namespace crux

#endif  // AGNI_SRC_PLATFORM_VENDOR_CATALOG_H_
