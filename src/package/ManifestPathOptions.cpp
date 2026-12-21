#include "package/ManifestPathOptions.hpp"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Diagnostic.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "toml_include.hpp"

namespace Agni::project::internal {
namespace fs = std::filesystem;

std::expected<fs::path, Error> ResolveRelativeManifestPath(
    const fs::path& root, const std::string& relative, const std::string& where,
    bool require_exists, bool directory, const std::string& abs_hint) {
  const fs::path given(relative);
  const bool has_root = given.is_absolute() || given.has_root_name() ||
                        given.has_root_directory();
  if (!relative.empty() && has_root && !abs_hint.empty()) {
    return PackageError("PKG0001", abs_hint);
  }
  const bool parent =
      std::any_of(given.begin(), given.end(),
                  [](const fs::path& part) { return part == ".."; });
  if (relative.empty() || has_root || parent) {
    return PackageError(
        "PKG0001",
        where + " paths must be relative to the package root, without '..'");
  }
  std::error_code error;
  const auto path = fs::weakly_canonical(root / given, error);
  const auto inside = path.lexically_relative(root);
  if (error || inside.empty() || *inside.begin() == ".." ||
      inside.is_absolute()) {
    return PackageError("PKG0001",
                        where + " path resolves outside the package root");
  }
  if (require_exists && (directory ? !fs::is_directory(path, error)
                                   : !fs::is_regular_file(path, error))) {
    return PackageError(
        "PKG0002",
        where + (directory ? " include is not a directory inside the package"
                           : " header is not a file inside the package"));
  }
  return path;
}

// Slice 3 (D793): an include root `${NAME}` or `${NAME}/rel/dir` outside the
// package. Trust rule: the root manifest (D-C288) may name only directories the
// user's environment points at (an SDK variable such as VULKAN_SDK), never a
// literal absolute path; NAME is a C identifier, its value an absolute path,
// `rel` has no `..` / root, and the canonical result (links resolved) stays
// under the canonical value. Values are never echoed.
std::expected<fs::path, Error> ResolveEnvManifestPath(const std::string& text,
                                                      const std::string& where,
                                                      fs::path& base_out,
                                                      bool require_exists) {
  const auto close = text.find('}');
  const auto name =
      close == std::string::npos ? std::string{} : text.substr(2, close - 2);
  const bool identifier = !name.empty() && name.size() <= 64 &&
                          !(name[0] >= '0' && name[0] <= '9') &&
                          std::all_of(name.begin(), name.end(), [](char c) {
                            return (c >= 'a' && c <= 'z') ||
                                   (c >= 'A' && c <= 'Z') ||
                                   (c >= '0' && c <= '9') || c == '_';
                          });
  const auto rest =
      close == std::string::npos ? std::string{} : text.substr(close + 1);
  if (!identifier || (!rest.empty() && rest[0] != '/')) {
    return PackageError(
        "PKG0001",
        where +
            " environment roots are ${NAME} or ${NAME}/relative/dir with an "
            "ASCII C identifier NAME");
  }
  const fs::path relative(rest.empty() ? std::string{} : rest.substr(1));
  if (relative.has_root_name() || relative.has_root_directory() ||
      std::any_of(relative.begin(), relative.end(),
                  [](const fs::path& part) { return part == ".."; })) {
    return PackageError("PKG0001", where + " ${" + name +
                                       "} sub-path must be relative, without "
                                       "'..'");
  }
  const auto value = Agni::TryEnvironmentValue(name.c_str());
  if (!value) {
    return PackageError("PKG0002", where + " " + value.error());
  }
  if (!*value || (*value)->empty()) {
    return PackageError("PKG0002",
                        where + " environment variable " + name + " is not set");
  }
  std::error_code error;
  const fs::path base_given(**value);
  if (!base_given.is_absolute()) {
    return PackageError("PKG0001", where + " environment variable " + name +
                                       " must hold an absolute path");
  }
  const auto base = fs::weakly_canonical(base_given, error);
  const auto path =
      error ? fs::path{}
            : (relative.empty() ? base
                                : fs::weakly_canonical(base / relative, error));
  // An empty relative result = no lexical path (another drive / UNC root):
  // outside too.
  const auto inside = path.lexically_relative(base);
  if (error || path.empty() || inside.empty() || *inside.begin() == ".." ||
      inside.is_absolute()) {
    return PackageError("PKG0001",
                        where + " ${" + name +
                            "} sub-path resolves outside " + name);
  }
  if (require_exists && !fs::is_directory(path, error)) {
    return PackageError("PKG0002",
                        where + " ${" + name + "} include is not a directory");
  }
  base_out = base;
  return path;
}

}  // namespace Agni::project::internal

namespace Agni::project::internal {
namespace {

std::expected<fs::path, Error> ResolveBuildPath(
    const fs::path& root, const std::string& raw, const std::string& where,
    std::vector<fs::path>& env_bases) {
  if (!raw.starts_with("${")) {
    return ResolveRelativeManifestPath(
        root, raw, where, false, true,
        where + " in " + "agni.toml" +
            " must be a relative path or ${ENV_VAR}/...; use --build-dir / "
            "--copy-to or AGNI_BUILD_DIR for absolute paths");
  }
  fs::path base;
  auto path = ResolveEnvManifestPath(raw, where, base, false);
  if (!path) {
    return path;
  }
  if (std::find(env_bases.begin(), env_bases.end(), base) == env_bases.end()) {
    env_bases.push_back(std::move(base));
  }
  return path;
}

}  // namespace
}  // namespace Agni::project::internal

namespace Agni::project::internal {

std::expected<void, Error> ParseBuildTable(const toml::table& data,
                                           const fs::path& canonical_root,
                                           Package& package) {
  if (!data.contains("build")) {
    return {};
  }
  const auto* build = data["build"].as_table();
  if (!build) {
    return PackageError("PKG0001", "[build] must be a table");
  }
  for (const auto& [field, value] : *build) {
    if (field.str() != "dir" && field.str() != "copy_to") {
      return PackageError("PKG0001",
                          "[build] supports only the dir and copy_to keys");
    }
    const std::string where = "[build] " + std::string(field.str());
    const auto* text = value.as_string();
    if (!text || text->get().empty() || text->get().size() > 4096) {
      return PackageError("PKG0001",
                          where +
                              " must be a non-empty string (at most 4096 "
                              "bytes)");
    }
    const std::string& raw = text->get();
    auto resolved =
        ResolveBuildPath(canonical_root, raw, where, package.build_env_bases);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }
    if (field.str() == "dir") {
      package.build_dir = raw;
      package.build_dir_path = std::move(*resolved);
    } else {
      package.copy_to = raw;
      package.copy_to_path = std::move(*resolved);
    }
  }
  return {};
}

}  // namespace Agni::project::internal
