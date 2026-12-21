#include "package/LockFormat.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include "package/Diagnostic.hpp"
#include "support/ToolName.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {

std::expected<void, Error> CheckLockFormat(
    const toml::table& data, const std::filesystem::path& lock_file) {
  const int64_t ver = data["format_version"].value_or(int64_t{0});
  if (ver != kLockFormatVersion && ver != kLockRegistryFormatVersion) {
    const std::string name = lock_file.filename().string();
    return PackageError("PKG0007", name +
                                       " is not format 3 or 4 (earlier locks are "
                                       "no longer read); delete " +
                                       name + " and run " +
                                       std::string(k_ToolName) + " fetch");
  }
  return {};
}

bool ValidLockChecksum(std::string_view text) {
  return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

// RF2.c PK.1: a locked `subdir` (the package's directory inside its git
// checkout) is a plain relative path of printable-ASCII segments: no `..`, `.`,
// empty segment, separator other than
// '/', or drive colon, so it cannot name anything outside the checkout.
bool LockedSubdir(std::string_view text) {
  if (text.empty() || text.size() > 1024) {
    return false;
  }
  for (size_t start = 0; start <= text.size();) {
    auto end = text.find('/', start);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const auto part = text.substr(start, end - start);
    if (part.empty() || part == "." || part == ".." ||
        std::any_of(part.begin(), part.end(), [](char c) {
          const auto byte = static_cast<unsigned char>(c);
          return byte <= 0x20 || byte >= 0x7f || c == '\\' || c == ':';
        })) {
      return false;
    }
    start = end + 1;
  }
  return true;
}

bool LowerHex64(std::string_view text) {
  return text.size() == 64 && std::all_of(text.begin(), text.end(), [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

}  // namespace Agni::project::internal
