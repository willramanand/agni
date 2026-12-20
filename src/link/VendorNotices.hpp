#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni
{

// D-C34: `<output file name>.THIRD_PARTY_NOTICES.txt` beside `output` (one per
// output, so two programs in one directory never overwrite each other's
// notices).
auto ThirdPartyNoticesPath(const std::filesystem::path& output) -> std::filesystem::path;
// D-C36 follow-up (D-C38): every file a vendored link of `output` depends on,
// for the input manifest to vouch for: each lib's DEPS / ARCHIVES / NOTICE.txt,
// every archive, and the output's notices file. Empty when `link.libs` is.
auto VendorNoopInputs(const VendorLink& link, const std::filesystem::path& vendorRoot,
                      const std::filesystem::path& output) -> std::vector<std::filesystem::path>;
// D-C8: writes the notices file (each lib's NOTICE.txt under a header) when
// `libs` is non-empty. Empty `libs`: removes a notices file only if Agni wrote
// it (first-line marker), so a rebuild that drops its vendored code leaves no
// stale notices and never deletes a user's file. Returns false + `error` on I/O
// failure.
auto WriteThirdPartyNotices(const std::filesystem::path& output, const std::vector<std::string>& libs,
                            const std::filesystem::path& vendorRoot, std::string& error) -> bool;

} // namespace Agni
