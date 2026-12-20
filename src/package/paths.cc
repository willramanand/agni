#include "package/paths.h"

#include <expected>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <system_error>

#include "package/diagnostic.h"
#include "package/discovery.h"
#include "support/tool_name.h"

namespace crux::project {
namespace fs = std::filesystem;
}  // namespace crux::project

namespace crux::project::internal {
namespace {

// Whether any entry occupies `path`. Unlike fs::exists this does not follow
// symlinks, so a dangling one counts. A status that cannot be read (say, a
// directory without search permission) is an error, never an answer: either
// answer would let a source walk skip a package boundary.
std::expected<bool, Error> PathOccupied(const fs::path& path) {
  std::error_code error;
  const auto status = fs::symlink_status(path, error);
  if (status.type() == fs::file_type::not_found) {
    return false;
  }
  if (error) {
    return PackageError(
        "PKG0003", "cannot inspect " + path.string() + "; check its permissions");
  }
  return true;
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project::internal {

std::optional<fs::path> ManifestIn(const fs::path& directory) {
  auto path = directory / "agni.toml";
  std::error_code ec;
  if (fs::is_regular_file(path, ec)) {
    return path;
  }
  return std::nullopt;
}

// A directory holding a manifest entry, a dangling symlink included, is its own
// package.
std::expected<bool, Error> HasManifest(const fs::path& directory) {
  return PathOccupied(directory / "agni.toml");
}

fs::path RequiredManifestIn(const fs::path& directory) {
  if (auto found = ManifestIn(directory)) {
    return *found;
  }
  return directory / "agni.toml";
}

std::string PortablePath(const fs::path& path, const fs::path& root) {
  auto relative = path.lexically_relative(root);
  return relative.empty() ? path.generic_string() : relative.generic_string();
}

fs::path NormalizeLogical(const fs::path& p) {
  std::error_code ec;
  auto abs = fs::absolute(p, ec);
  auto norm = (ec ? p : abs).lexically_normal();
  while (norm.has_relative_path()) {
    const auto last = norm.filename();
    if (!last.empty() && last != ".") {
      break;
    }
    const auto parent = norm.parent_path();
    if (parent == norm || parent.empty()) {
      break;
    }
    norm = parent;
  }
  return norm;
}

std::expected<fs::path, Error> ContainedPath(const fs::path& root,
                                              const std::string& relative) {
  if (fs::path(relative).is_absolute()) {
    return PackageError("PKG0001",
                        "package source paths must be relative: " + relative);
  }
  // A name the OS cannot inspect (a segment over NAME_MAX, say) is refused,
  // never thrown.
  std::error_code error;
  auto path = fs::weakly_canonical(root / relative, error);
  if (error) {
    return PackageError("PKG0001",
                        "package source path cannot be resolved: " + relative);
  }
  auto at = path.begin();
  for (const auto& part : root) {
    if (at == path.end() || *at++ != part) {
      return PackageError(
          "PKG0001", "package source escapes its declared root: " + relative);
    }
  }
  return path;
}

}  // namespace crux::project::internal

namespace crux::project {

std::optional<fs::path> FindManifestFile(const fs::path& directory) {
  return internal::ManifestIn(directory);
}

fs::path LockPath(const fs::path& scope_root) {
  return scope_root / "agni.lock";
}

std::expected<fs::path, Error> TryDiscover(const fs::path& start,
                                            fs::path* logical_out) {
  auto root = internal::NormalizeLogical(start);
  std::error_code ec;
  if (!fs::exists(root, ec) || ec) {
    return internal::PackageError(
        "PKG0002",
        "requested manifest/directory does not exist: " + root.string());
  }
  if (fs::is_regular_file(root, ec) && !ec) {
    const auto name = root.filename().string();
    if (name != "agni.toml") {
      return internal::PackageError(
          "PKG0001",
          "--manifest-path must name agni.toml or its containing directory");
    }
    root = root.parent_path();
  }
  for (;;) {
    if (internal::ManifestIn(root)) {
      if (logical_out) {
        *logical_out = root;
      }
      auto canonical = fs::canonical(root, ec);
      if (ec) {
        return internal::PackageError(
            "PKG0002", "cannot resolve directory: " + root.string());
      }
      return canonical;
    }
    const auto legacy = internal::PathOccupied(root / "crux.toml");
    if (!legacy) {
      return std::unexpected(legacy.error());
    }
    if (*legacy) {
      return internal::PackageError(
          "PKG0002",
          "legacy project found. Convert it to agni.toml before using Agni");
    }
    if (root == root.parent_path()) {
      return internal::PackageError("PKG0002",
                                    "no agni.toml found; create a project with " +
                                        std::string(tool_name) + " new NAME");
    }
    root = root.parent_path();
  }
}

// Wave R6: remove once cli/lsp switch to Try*
fs::path Discover(const fs::path& start, fs::path* logical_out) {
  auto result = TryDiscover(start, logical_out);
  if (!result) {
    throw result.error();
  }
  return std::move(*result);
}

}  // namespace crux::project

namespace crux::project::internal {

// Tool and dependency trees a source walk never enters (hidden directories are
// skipped too).
const std::set<std::string>& UnownedDirectories() {
  static const std::set<std::string> kNames = {
      "third_party",   "vendor",      "build",
      "build-release", "build-linux", "build-linux-release"};
  return kNames;
}

}  // namespace crux::project::internal
