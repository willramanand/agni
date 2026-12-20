#include "cli/clean_command.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <system_error>

#include "cli/compiler_inputs.h"
#include "cli/project_report.h"
#include "diagnostic_render.hpp"
#include "package/discovery.h"
#include "package/error.h"
#include "platform/environment.h"
#include "platform/files.h"

namespace crux::cli {
namespace fs = std::filesystem;
namespace {
std::string FormatBytes(std::uintmax_t bytes) {
  if (bytes < 1024) {
    return std::to_string(bytes) + " B";
  }
  if (bytes < std::uintmax_t{1024} * 1024) {
    const auto tenths = (bytes * 10) / 1024;
    return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) +
           " KiB";
  }
  const auto tenths = (bytes * 10) / (std::uintmax_t{1024} * 1024);
  return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) +
         " MiB";
}
}  // namespace

std::expected<int, project::Error> RunCleanCommand(
    const fs::path& manifest, const std::string& cli_build_dir,
    const ProjectReport& report) {
  fs::path root;
  // Wave R6: remove once callees switch to Try*
  try {
    root = project::Discover(manifest);
  } catch (const project::Error& e) {
    return std::unexpected(e);
  } catch (const std::exception& e) {
    return std::unexpected(project::Error("PKG0002", e.what()));
  }
  std::size_t removed_files = 0;
  std::size_t removed_dirs = 0;
  std::uintmax_t removed_bytes = 0;
  const auto remove_dir_tree =
      [&](const fs::path& full) -> std::expected<void, project::Error> {
    std::error_code ec;
    for (fs::recursive_directory_iterator
             it(full, fs::directory_options::skip_permission_denied, ec),
         end;
         !ec && it != end; it.increment(ec)) {
      std::error_code f_ec;
      if (it->is_regular_file(f_ec) && !f_ec) {
        ++removed_files;
        const auto sz = fs::file_size(it->path(), f_ec);
        if (!f_ec) {
          removed_bytes += sz;
        }
      }
    }
    std::error_code rm_ec;
    fs::remove_all(full, rm_ec);
    if (rm_ec) {
      return std::unexpected(project::Error(
          "PKG0002", "cannot remove " + full.string() + ": " + rm_ec.message()));
    }
    ++removed_dirs;
    return {};
  };
  const auto clean_dir =
      [&](const fs::path& rel) -> std::expected<void, project::Error> {
    std::error_code ec;
    const auto full = root / rel;
    const auto status = fs::symlink_status(full, ec);
    if (ec || status.type() == fs::file_type::not_found) {
      return {};
    }
    if (rel.has_parent_path()) {
      if (const auto ok = crux::TryRequireNoLinks(root, rel.parent_path(),
                                                  "clean artifact parent");
          !ok) {
        return std::unexpected(project::Error("PKG0002", ok.error()));
      }
    }
    if (status.type() != fs::file_type::directory) {
      return {};
    }
    return remove_dir_tree(full);
  };
  const auto env_build = crux::AgniEnv("BUILD_DIR");
  const bool cli_or_env_build =
      !cli_build_dir.empty() || (env_build && !env_build->empty());
  const auto state_dir = std::string(".agni");
  std::optional<fs::path> configured_build_dir;
  if (!cli_or_env_build) {
    // Wave R6: remove once callees switch to Try*
    try {
      configured_build_dir = project::ConfiguredBuildDir(root);
    } catch (const project::Error& e) {
      return std::unexpected(e);
    } catch (const std::exception& e) {
      return std::unexpected(project::Error("PKG0002", e.what()));
    }
  }
  const auto effective_build_root =
      ResolveBuildRoot(root, cli_build_dir, configured_build_dir);
  if (const auto ok = clean_dir(".agni"); !ok) {
    return std::unexpected(ok.error());
  }
  if (const auto ok = clean_dir(fs::path("target") / "fuzz"); !ok) {
    return std::unexpected(ok.error());
  }
  if (const auto ok = clean_dir(fs::path("build") / "doc"); !ok) {
    return std::unexpected(ok.error());
  }
  if (!crux::SamePath(effective_build_root, root / state_dir / "build") &&
      !crux::SamePath(effective_build_root, root / state_dir) &&
      !crux::SamePath(effective_build_root, root / ".agni/build") &&
      !crux::SamePath(effective_build_root, root / ".crux/build")) {
    std::error_code ec;
    const auto status = fs::symlink_status(effective_build_root, ec);
    if (!ec && status.type() != fs::file_type::not_found) {
      if (status.type() == fs::file_type::symlink) {
        return std::unexpected(
            project::Error("PKG0003",
                           "refusing to clean symlink build directory: " +
                               effective_build_root.string()));
      }
      if (status.type() == fs::file_type::directory) {
        std::error_code canon_ec;
        const auto canon_target =
            fs::weakly_canonical(effective_build_root, canon_ec);
        const auto rel_to_target = root.lexically_relative(canon_target);
        const bool is_ancestor_of_root = !rel_to_target.empty() &&
                                         !rel_to_target.is_absolute() &&
                                         *rel_to_target.begin() != "..";
        if (canon_ec || canon_target.empty() ||
            crux::SamePath(canon_target, root) ||
            crux::SamePath(canon_target, canon_target.root_path()) ||
            crux::SamePath(canon_target, root.root_path()) ||
            is_ancestor_of_root) {
          return std::unexpected(
              project::Error("PKG0003",
                             "refusing to clean unsafe build directory: " +
                                 effective_build_root.string()));
        }
        const auto inside = effective_build_root.lexically_relative(root);
        if (!inside.empty() && !inside.is_absolute() &&
            *inside.begin() != "..") {
          if (const auto ok = crux::TryRequireNoLinks(
                  root, inside, "clean build directory");
              !ok) {
            return std::unexpected(project::Error("PKG0002", ok.error()));
          }
        }
        if (const auto ok = remove_dir_tree(effective_build_root); !ok) {
          return std::unexpected(ok.error());
        }
      }
    }
  }
  for (const auto* parent : {"target", "build"}) {
    std::error_code ec;
    const auto p = root / parent;
    if (fs::symlink_status(p, ec).type() == fs::file_type::directory &&
        fs::is_empty(p, ec) && !ec) {
      fs::remove(p, ec);
    }
  }
  if (!report.json && !report.quiet) {
    const auto p = crux::ansi_palette(report.color);
    if (removed_files > 0 || removed_dirs > 0) {
      std::cerr << p.green_bold << "Cleaned" << p.reset << ' ' << removed_files
                << " file(s) (" << FormatBytes(removed_bytes) << ")\n";
    } else {
      std::cerr << "Nothing to clean\n";
    }
  }
  report.Emit(0);
  return 0;
}

}  // namespace crux::cli
