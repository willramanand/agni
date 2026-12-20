#include "source/ShippedStd.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "config.hpp"
#include "native_tools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni {

bool native_tools::development() {
  static const bool located = [] {
    const auto exe = TryExecutablePath();
    if (!exe) {
      return false;
    }
    const auto dir = exe->parent_path();
    if (!dir.is_absolute()) {
      return false;
    }
    // Match the actual build directory, including a multi-config generator's
    // configuration subdirectory. A copied binary must use its own
    // installation.
    const fs::path build{AGNI_DEVELOPMENT_BINARY_DIR};
    std::error_code ec;
    bool development = build.is_absolute() && fs::equivalent(dir, build, ec);
    std::string_view configs = AGNI_DEVELOPMENT_CONFIGS;
    while (!development && !configs.empty() && build.is_absolute()) {
      const auto sep = configs.find(';');
      const auto config = configs.substr(0, sep);
      if (!config.empty() && config == dir.filename().string()) {
        development = fs::equivalent(dir.parent_path(), build, ec);
      }
      if (sep == std::string_view::npos) {
        break;
      }
      configs.remove_prefix(sep + 1);
    }
    return development;
  }();
  return located;
}

const std::filesystem::path& shipped_std_root() {
  namespace fs = std::filesystem;
  static const fs::path root = []() -> fs::path {
    const auto exe = TryExecutablePath();
    if (!exe) {
      return {};
    }
    const auto dir = exe->parent_path();
    if (!dir.is_absolute()) {
      return {};
    }

    const bool development = native_tools::development();
    std::error_code ec;
    const fs::path candidate =
        development ? fs::path(CRUX_STDLIB_DIR)
                    : dir.parent_path() / "share" / "agni" / "stdlib";
    if (!candidate.is_absolute()) {
      return {};
    }
    auto canonical = fs::canonical(candidate, ec);
    if (ec || !fs::is_directory(canonical / "std", ec)) {
      return {};
    }
    return canonical;
  }();
  return root;
}

std::string shipped_std_text(std::string_view relative) {
  const auto& root = shipped_std_root();
  if (root.empty()) {
    return {};
  }
  const auto read =
      ReadBounded(root / std::filesystem::path(relative), 1U << 20U);
  return read.status == BoundedRead::kOk ? read.text : std::string{};
}

}  // namespace Agni
