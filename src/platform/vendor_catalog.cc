#include "platform/vendor_catalog.h"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/environment.h"

namespace crux {
namespace fs = std::filesystem;

namespace {
// Library names as vendor_c.py lib_dir() accepts them: never a path, never
// `..`.
bool VendorName(std::string_view name) {
  if (name.empty() || name.size() > 64) {
    return false;
  }
  for (const char c : name) {
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
          c == '_')) {
      return false;
    }
  }
  return name.front() != '-' && name.front() != '_';
}

// Non-empty, trimmed lines of a small text file (ARCHIVES / DEPS); false if
// unreadable.
bool ReadLines(const fs::path& path, std::vector<std::string>& lines) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  std::string line;
  while (std::getline(in, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
      line.pop_back();
    }
    if (!line.empty()) {
      lines.push_back(line);
    }
  }
  return true;
}
}  // namespace

VendorLink VendorLinkInputs(const std::vector<std::string>& needed,
                            const fs::path& vendor_root) {
  VendorLink result;
  // Depth-first post-order (deps first), reversed: every library before its
  // deps, each once. A library on the current path again = cycle.
  enum class Mark { kNone, kActive, kDone };
  std::vector<std::pair<std::string, Mark>> marks;
  std::vector<std::string> post;
  auto mark_of = [&](const std::string& name) -> Mark& {
    for (auto& entry : marks) {
      if (entry.first == name) {
        return entry.second;
      }
    }
    return marks.emplace_back(name, Mark::kNone).second;
  };
  auto visit = [&](auto& self, const std::string& name,
                   std::size_t depth) -> bool {
    if (!VendorName(name)) {
      result.error = "invalid vendored library name '" + name + "'";
      return false;
    }
    if (depth > 64) {
      result.error =
          "vendored library dependencies nest deeper than 64 at '" + name + "'";
      return false;
    }
    if (mark_of(name) == Mark::kDone) {
      return true;
    }
    if (mark_of(name) == Mark::kActive) {
      result.error = "vendored library dependency cycle through '" + name + "'";
      return false;
    }
    mark_of(name) = Mark::kActive;
    std::vector<std::string> deps;
    if (!ReadLines(vendor_root / name / "DEPS", deps)) {
      result.error = "vendored library '" + name + "' is not installed under " +
                     vendor_root.string() + " (no DEPS)";
      return false;
    }
    // Reverse so the reversed post-order keeps DEPS order (curl: aws-lc,
    // nghttp2, c-ares).
    for (auto dep = deps.rbegin(); dep != deps.rend(); ++dep) {
      if (!self(self, *dep, depth + 1)) {
        return false;
      }
    }
    mark_of(name) = Mark::kDone;
    post.push_back(name);
    return true;
  };
  for (auto lib = needed.rbegin(); lib != needed.rend(); ++lib) {
    if (!visit(visit, *lib, 0)) {
      return {{}, {}, result.error};
    }
  }
  result.libs.assign(post.rbegin(), post.rend());
  for (const auto& lib : result.libs) {
    std::vector<std::string> names;
    if (!ReadLines(vendor_root / lib / "ARCHIVES", names) || names.empty()) {
      return {{}, {}, "vendored library '" + lib + "' lists no ARCHIVES"};
    }
    for (const auto& name : names) {
      const fs::path file = vendor_root / lib / name;
      std::error_code error;
      if (name.find_first_of("/\\:") != std::string::npos || name == ".." ||
          !fs::is_regular_file(file, error)) {
        std::string message = "vendored archive '";
        message.append(name).append("' of '").append(lib).append(
            "' is missing");
        return {{}, {}, message};
      }
      result.archives.push_back(file);
    }
  }
  return result;
}

fs::path VendorRootFor(const fs::path& compiler) {
  return compiler.parent_path().parent_path() / "lib" / "agni" / "vendor";
}

std::expected<fs::path, std::string> TryVendorRoot() {
  const auto root = TryEnvironmentValue("AGNI_INTERNAL_VENDOR_ROOT");
  if (!root) {
    return std::unexpected(root.error());
  }
  if (*root && !(*root)->empty()) {
    return fs::path(**root);
  }
  const auto exe = TryExecutablePath();
  if (!exe) {
    return std::unexpected(exe.error());
  }
  fs::path installed = VendorRootFor(*exe);
  std::error_code error;
  if (fs::is_directory(installed, error)) {
    return installed;
  }
  fs::path staged = exe->parent_path() / "vendor-stage";
  if (fs::is_directory(staged, error)) {
    return staged;
  }
  return installed;
}

// Wave R6: remove once callers use Try*
fs::path VendorRoot() {
  auto root = TryVendorRoot();
  if (!root) {
    throw std::runtime_error(root.error());
  }
  return std::move(*root);
}

}  // namespace crux
