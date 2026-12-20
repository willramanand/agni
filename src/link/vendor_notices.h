#ifndef AGNI_SRC_LINK_VENDOR_NOTICES_H_
#define AGNI_SRC_LINK_VENDOR_NOTICES_H_

#include <filesystem>
#include <string>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni {

// D-C34: `<output file name>.THIRD_PARTY_NOTICES.txt` beside `output` (one per
// output, so two programs in one directory never overwrite each other's
// notices).
std::filesystem::path ThirdPartyNoticesPath(
    const std::filesystem::path& output);
// D-C36 follow-up (D-C38): every file a vendored link of `output` depends on,
// for the input manifest to vouch for: each lib's DEPS / ARCHIVES / NOTICE.txt,
// every archive, and the output's notices file. Empty when `link.libs` is.
std::vector<std::filesystem::path> VendorNoopInputs(
    const VendorLink& link, const std::filesystem::path& vendor_root,
    const std::filesystem::path& output);
// D-C8: writes the notices file (each lib's NOTICE.txt under a header) when
// `libs` is non-empty. Empty `libs`: removes a notices file only if Agni wrote
// it (first-line marker), so a rebuild that drops its vendored code leaves no
// stale notices and never deletes a user's file. Returns false + `error` on I/O
// failure.
bool WriteThirdPartyNotices(const std::filesystem::path& output,
                            const std::vector<std::string>& libs,
                            const std::filesystem::path& vendor_root,
                            std::string& error);

}  // namespace Agni

#endif  // AGNI_SRC_LINK_VENDOR_NOTICES_H_
