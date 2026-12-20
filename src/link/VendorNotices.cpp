#include "link/VendorNotices.hpp"

#include <filesystem>
#include <fstream>
#include <ios>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "platform/VendorCatalog.hpp"

namespace Agni {
namespace fs = std::filesystem;

fs::path ThirdPartyNoticesPath(const fs::path& output) {
  return output.parent_path() /
         (output.filename().string() + ".THIRD_PARTY_NOTICES.txt");
}

std::vector<fs::path> VendorNoopInputs(const VendorLink& link,
                                       const fs::path& vendor_root,
                                       const fs::path& output) {
  std::vector<fs::path> files;
  if (link.m_Libs.empty()) {
    return files;
  }
  for (const auto& lib : link.m_Libs) {
    for (const char* name : {"DEPS", "ARCHIVES", "NOTICE.txt"}) {
      files.push_back(vendor_root / lib / name);
    }
  }
  files.insert(files.end(), link.m_Archives.begin(), link.m_Archives.end());
  files.push_back(ThirdPartyNoticesPath(output));
  return files;
}

bool WriteThirdPartyNotices(const fs::path& output,
                            const std::vector<std::string>& libs,
                            const fs::path& vendor_root, std::string& error) {
  // First-line marker: only a file that starts with it is ours to remove.
  static constexpr std::string_view kMarker =
      "Third-party software linked into ";
  const fs::path path = ThirdPartyNoticesPath(output);
  if (libs.empty()) {
    std::string first;
    {
      std::ifstream in(path, std::ios::binary);
      if (!in || !std::getline(in, first) || !first.starts_with(kMarker)) {
        return true;
      }
    }
    std::error_code removed;
    fs::remove(path, removed);
    if (removed) {
      error = "cannot remove stale " + path.string();
      return false;
    }
    return true;
  }
  std::string text = std::string(kMarker) + output.filename().string() +
                     " (vendored by the Agni toolchain).\n";
  for (const auto& lib : libs) {
    std::ifstream in(vendor_root / lib / "NOTICE.txt", std::ios::binary);
    if (!in) {
      error = "vendored library '" + lib + "' has no NOTICE.txt";
      return false;
    }
    std::ostringstream body;
    body << in.rdbuf();
    text += "\n==== " + lib + " ====\n" + body.str();
    if (!text.empty() && text.back() != '\n') {
      text += '\n';
    }
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << text;
  if (!out.flush()) {
    error = "cannot write " + path.string();
    return false;
  }
  return true;
}

}  // namespace Agni
