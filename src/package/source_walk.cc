#include "package/source_walk.h"

#include <algorithm>
#include <expected>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#include "git_source.hpp"
#include "package/diagnostic.h"
#include "package/discovery.h"
#include "package/error.h"
#include "package/manifest.h"
#include "package/package_graph.h"
#include "package/paths.h"

namespace crux::project {
namespace fs = std::filesystem;
}  // namespace crux::project

namespace crux::project::internal {
namespace {

// Regular .agni files under `directory`, in sorted order. Links are neither
// followed nor formatted (a rename would replace the link), and `package_root`,
// when given, keeps the walk inside that package: a nested directory with its
// own manifest is another package.
std::expected<void, Error> CollectSources(const fs::path& directory,
                                           const fs::path* package_root,
                                           std::set<fs::path>& sources) {
  std::error_code ec;
  if (!fs::is_directory(directory, ec) || ec) {
    return {};
  }
  for (auto iterator = fs::recursive_directory_iterator(directory, ec);
       !ec && iterator != fs::recursive_directory_iterator();
       iterator.increment(ec)) {
    const auto& entry = *iterator;
    std::error_code status_ec;
    const auto own = entry.symlink_status(status_ec).type();
    if (status_ec) {
      return PackageError("PKG0003", "cannot inspect " + entry.path().string() +
                                         "; check its permissions");
    }
    if (own == fs::file_type::directory) {
      const auto name = entry.path().filename().string();
      bool has_manifest = false;
      if (package_root && entry.path() != *package_root) {
        const auto has = HasManifest(entry.path());
        if (!has) return std::unexpected(has.error());
        has_manifest = *has;
      }
      if (name.starts_with('.') || UnownedDirectories().contains(name) ||
          has_manifest) {
        iterator.disable_recursion_pending();
      }
      continue;
    }
    if (own == fs::file_type::regular && entry.path().extension() == ".agni") {
      sources.insert(entry.path().lexically_normal());
    }
  }
  if (ec) {
    return PackageError("PKG0003", "cannot scan " + directory.string() + ": " +
                                       ec.message());
  }
  return {};
}

std::expected<std::vector<fs::path>, Error> TryPackageSources(
    const fs::path& root) {
  const auto package = ReadPackage(GitFetch::unprepared, root, root, {}, {},
                                   nullptr, nullptr, false);
  if (!package) return std::unexpected(package.error());
  std::set<fs::path> sources;
  for (const auto& directory :
       {package->source_root, root / "tests", root / "examples"}) {
    if (auto ok = CollectSources(directory, &root, sources); !ok) {
      return std::unexpected(ok.error());
    }
  }
  std::error_code ec;
  if (fs::is_regular_file(package->entry, ec) && !ec &&
      package->entry.extension() == ".agni") {
    sources.insert(package->entry.lexically_normal());
  }
  return std::vector<fs::path>{sources.begin(), sources.end()};
}

std::expected<std::vector<fs::path>, Error> TryModuleSources(
    const Package& package) {
  std::set<fs::path> sources;
  if (auto ok = CollectSources(package.source_root, &package.root, sources);
      !ok) {
    return std::unexpected(ok.error());
  }
  // A source root that is the package root also holds the tests and examples,
  // which are programs of their own, not modules of the package.
  std::error_code ec;
  if (fs::is_directory(package.source_root, ec) && !ec) {
    const bool same = fs::equivalent(package.source_root, package.root, ec);
    if (ec) {
      return PackageError("PKG0003", "cannot compare " +
                                         package.source_root.string() +
                                         " and " + package.root.string());
    }
    if (same) {
      for (const auto& name : {"tests", "examples"}) {
        const auto skipped = (package.root / name).lexically_normal();
        std::erase_if(sources, [&](const fs::path& file) {
          return std::mismatch(skipped.begin(), skipped.end(), file.begin(),
                               file.end())
                     .first == skipped.end();
        });
      }
    }
  }
  return std::vector<fs::path>{sources.begin(), sources.end()};
}

}  // namespace
}  // namespace crux::project::internal

namespace crux::project {

// Wave R6: remove once cli/lsp switch to Try*
std::vector<fs::path> PackageSources(const fs::path& root) {
  auto result = internal::TryPackageSources(root);
  if (!result) throw result.error();
  return std::move(*result);
}

// Wave R6: remove once cli/lsp switch to Try*
std::vector<fs::path> ModuleSources(const Package& package) {
  auto result = internal::TryModuleSources(package);
  if (!result) throw result.error();
  return std::move(*result);
}

// Wave R6: remove once cli/lsp switch to Try*
std::vector<fs::path> DirectorySources(const fs::path& directory) {
  auto result = TryDirectorySources(directory);
  if (!result) throw Error("PKG0003", result.error());
  return std::move(*result);
}

std::expected<std::vector<fs::path>, SourceWalkError>
TryDiscoverPackageSources(const fs::path& start) {
  auto root = TryDiscover(start);
  if (!root) {
    return std::unexpected(
        SourceWalkError{!root.error().code.empty(), root.error().what()});
  }
  auto sources = internal::TryPackageSources(*root);
  if (!sources) {
    return std::unexpected(
        SourceWalkError{!sources.error().code.empty(), sources.error().what()});
  }
  return std::move(*sources);
}

std::expected<std::vector<fs::path>, std::string> TryDirectorySources(
    const fs::path& directory) {
  std::set<fs::path> sources;
  auto ok = internal::CollectSources(directory, nullptr, sources);
  if (!ok) {
    return std::unexpected(std::string(ok.error().what()));
  }
  return std::vector<fs::path>{sources.begin(), sources.end()};
}

}  // namespace crux::project
