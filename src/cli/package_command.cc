#include "cli/package_command.h"

#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>

#include "cli/project_options.h"
#include "cli/project_report.h"
#include "package/add.h"
#include "package/discovery.h"
#include "package/error.h"
#include "package/resolve.h"
#include "registry_source.hpp"
#include "support/tool_name.h"
#include "upgrade.hpp"

namespace crux::cli {
namespace {
namespace fs = std::filesystem;
namespace cp = crux::project;
fs::path TryDiscoverProjectRoot(const fs::path& manifest) {
  try {
    return cp::Discover(manifest);
  } catch (const std::exception&) {
    return {};
  }
}

void RunNew(const ProjectOptions& options, ProjectReport& report) {
  if (options.positional.size() != 1 || report.locked) {
    throw cp::Error("PKG0001",
                    "new requires one destination and cannot use --locked");
  }
  cp::CreateProject(fs::absolute(options.positional[0]).lexically_normal(),
                    options.library);
}

void RunLogin(const ProjectOptions& options, ProjectReport& report) {
  if (!options.positional.empty() ||
      (options.registry.has_login_device && options.registry.has_login_token)) {
    throw cp::Error(
        "PKG0001",
        "login takes [--registry R] and at most one of --device | --token");
  }
  const fs::path proj_root = TryDiscoverProjectRoot(options.manifest);
  const auto cfg = cp::resolve_registry_config(
      proj_root, options.registry.selector, report.offline, !report.offline);
  std::string who;
  if (options.registry.has_login_token) {
    std::string tok = options.registry.login_token;
    if (tok.empty()) {
      std::getline(std::cin, tok);
    }
    while (!tok.empty() && (tok.back() == '\r' || tok.back() == '\n' ||
                            tok.back() == ' ' || tok.back() == '\t')) {
      tok.pop_back();
    }
    if (tok.empty()) {
      throw cp::Error("PKG0001", "no token provided on --token or stdin");
    }
    who = cp::registry_whoami(cfg, tok);
    cp::save_registry_token(cfg, tok);
  } else if (options.registry.has_login_device) {
    who = cp::registry_login_device(cfg);
  } else {
    who = cp::registry_login_browser(cfg);
  }
  if (!report.json && !report.quiet) {
    std::cout << "Logged in to " << cfg.canonical_url << " as " << who << "\n";
  }
}

void RunLogout(const ProjectOptions& options, ProjectReport& report) {
  if (!options.positional.empty()) {
    throw cp::Error("PKG0001",
                    "logout takes [--registry R] with no positional args");
  }
  const fs::path proj_root = TryDiscoverProjectRoot(options.manifest);
  const auto cfg = cp::resolve_registry_config(
      proj_root, options.registry.selector, true, false);
  const bool removed = cp::remove_registry_token(cfg);
  if (!report.json && !report.quiet) {
    std::cout << (removed ? "Removed credentials for " : "Not logged in to ")
              << cfg.canonical_url << "\n";
  }
}

void RunPublish(const ProjectOptions& options, ProjectReport& report) {
  if (!options.positional.empty()) {
    throw cp::Error("PKG0001",
                    "publish takes no positional arguments (use [--dry-run] "
                    "[--allow-dirty] [--registry R])");
  }
  const auto root = cp::Discover(options.manifest);
  auto summary =
      cp::registry_publish(root, options.registry.selector, options.dry_run,
                           options.registry.allow_dirty);
  if (!report.json && !report.quiet) {
    if (summary.dry_run) {
      std::cout << "Dry-run publish " << summary.name << " " << summary.version
                << " (" << summary.files.size() << " files, "
                << summary.uncompressed_bytes << " bytes raw, "
                << summary.compressed_bytes << " bytes .tar.gz)\n"
                << "archive_sha256: " << summary.archive_sha256 << "\n"
                << "tree_checksum:  " << summary.tree_blake3 << "\n";
      for (const auto& f : summary.files) {
        std::cout << "  " << f << "\n";
      }
    } else {
      std::cout << "Published " << summary.name << " " << summary.version
                << " to " << summary.registry << " (" << summary.archive_sha256
                << ")\n";
    }
  }
  report.publish_summary = std::move(summary);
}

void RunYank(const ProjectOptions& options, ProjectReport& report) {
  if (options.positional.size() != 1) {
    throw cp::Error("PKG0001",
                    "yank requires <PKG>@<VER> [--undo] [--reason R]");
  }
  const auto at = options.positional[0].find('@');
  if (at == std::string::npos || at == 0 ||
      at + 1 >= options.positional[0].size()) {
    throw cp::Error("PKG0001", "yank target must be <PKG>@<VER>");
  }
  const std::string pkg_name = options.positional[0].substr(0, at);
  const std::string ver = options.positional[0].substr(at + 1);
  const fs::path proj_root = TryDiscoverProjectRoot(options.manifest);
  const auto cfg = cp::resolve_registry_config(
      proj_root, options.registry.selector, report.offline, !report.offline);
  cp::registry_yank(cfg, pkg_name, ver, options.registry.yank_undo,
                    options.registry.yank_reason);
  if (!report.json && !report.quiet) {
    std::cout << (options.registry.yank_undo ? "Unyanked " : "Yanked ")
              << pkg_name << "@" << ver << " on " << cfg.canonical_url << "\n";
  }
}

void RunOwner(const ProjectOptions& options, ProjectReport& report) {
  std::string op;
  std::string pkg_name;
  std::string target_login;
  if (!options.registry.owner_add_login.empty() ||
      !options.registry.owner_remove_login.empty() ||
      options.registry.owner_list) {
    if (options.positional.size() != 1 ||
        (!options.registry.owner_add_login.empty() &&
         !options.registry.owner_remove_login.empty()) ||
        (options.registry.owner_list &&
         (!options.registry.owner_add_login.empty() ||
          !options.registry.owner_remove_login.empty()))) {
      throw cp::Error(
          "PKG0001",
          "owner requires (--add LOGIN | --remove LOGIN | --list) PKG");
    }
    pkg_name = options.positional[0];
    if (!options.registry.owner_add_login.empty()) {
      op = "add";
      target_login = options.registry.owner_add_login;
    } else if (!options.registry.owner_remove_login.empty()) {
      op = "remove";
      target_login = options.registry.owner_remove_login;
    } else {
      op = "list";
    }
  } else if (!options.positional.empty() &&
             (options.positional[0] == "add" ||
              options.positional[0] == "remove" ||
              options.positional[0] == "list")) {
    op = options.positional[0];
    if (op == "list") {
      if (options.positional.size() != 2) {
        throw cp::Error("PKG0001", "owner list requires PKG");
      }
      pkg_name = options.positional[1];
    } else {
      if (options.positional.size() != 3) {
        throw cp::Error("PKG0001",
                        "owner " + op + " requires PKG GITHUB_LOGIN");
      }
      pkg_name = options.positional[1];
      target_login = options.positional[2];
    }
  } else {
    throw cp::Error("PKG0001",
                    "owner requires (add|remove|list) PKG [LOGIN] or "
                    "(--add|--remove|--list) PKG");
  }
  const fs::path proj_root = TryDiscoverProjectRoot(options.manifest);
  const auto cfg = cp::resolve_registry_config(
      proj_root, options.registry.selector, report.offline, !report.offline);
  if (op == "list") {
    report.owners_list = cp::registry_owners(cfg, pkg_name);
    report.owners_listed = true;
    if (!report.json && !report.quiet) {
      for (const auto& [login, added_at] : report.owners_list) {
        std::cout << login << (added_at.empty() ? "" : " (" + added_at + ")")
                  << "\n";
      }
    }
  } else {
    cp::registry_owner_mutate(cfg, pkg_name, target_login, op == "add");
    if (!report.json && !report.quiet) {
      std::cout << (op == "add" ? "Added owner " : "Removed owner ")
                << target_login << " on " << pkg_name << "\n";
    }
  }
}

void RunUpgrade(const ProjectOptions& options, ProjectReport& report) {
  if (!options.positional.empty()) {
    throw cp::Error("PKG0001",
                    report.command + " takes no positional arguments");
  }
  if (options.git.has_version && options.git.version.empty()) {
    throw cp::Error("PKG0001",
                    "--version takes a version string (e.g. 0.5.0 or v0.5.0)");
  }
  if (options.upgrade.has_repo && options.upgrade.repo.empty()) {
    throw cp::Error("PKG0001", "--repo takes owner/repo");
  }
  if (options.upgrade.has_api_url && options.upgrade.api_url.empty()) {
    throw cp::Error("PKG0001", "--api-url takes a URL");
  }
  cp::UpgradeOptions opts;
  opts.check_only = options.upgrade.check;
  opts.force = options.upgrade.force;
  opts.quiet = report.quiet;
  opts.verbose = options.verbose;
  opts.json = report.json;
  opts.version = options.git.version;
  opts.repo = options.upgrade.repo;
  opts.api_url = options.upgrade.api_url;
  auto res = cp::run_upgrade(opts);
  if (!res) {
    throw res.error();
  }
  if (!report.json && !report.quiet) {
    if (res->check_only) {
      if (res->update_available) {
        std::cout << "Update available: " << res->current_version << " -> "
                  << res->target_version << " (" << res->asset_name << ")\n";
      } else if (!opts.version.empty() &&
                 res->target_version != res->current_version) {
        std::cout << "Release " << res->target_version
                  << " is available (current: " << res->current_version
                  << ", asset: " << res->asset_name << ")\n";
      } else {
        std::cout << crux::tool_name << " " << res->current_version
                  << " is already up to date (latest: " << res->target_version
                  << ")\n";
      }
    } else if (!res->upgraded) {
      std::cout << crux::tool_name << " " << res->current_version
                << " is already up to date (use --force to reinstall)\n";
    } else {
      std::cout << "Upgraded " << crux::tool_name << " from "
                << res->current_version << " to " << res->target_version
                << " in " << res->install_root << "\n";
    }
  }
  report.upgrade_result = std::move(*res);
}

void RunAdd(const ProjectOptions& options, ProjectReport& report) {
  const bool empty_git_arg =
      (options.git.has_url && options.git.url.empty()) ||
      (options.git.has_rev && options.git.rev.empty()) ||
      (options.git.has_tag && options.git.tag.empty()) ||
      (options.git.has_branch && options.git.branch.empty()) ||
      (options.git.has_version && options.git.version.empty()) ||
      (options.git.has_subdir && options.git.subdir.empty()) ||
      (options.git.has_package && options.git.package.empty());
  const bool has_git_flags = options.git.has_rev || options.git.has_tag ||
                             options.git.has_branch ||
                             options.git.has_version ||
                             options.git.has_subdir || options.git.has_package;
  if (empty_git_arg || (!options.path.empty() && options.git.has_url) ||
      (has_git_flags && !options.git.has_url) ||
      ((!options.path.empty() || options.git.has_url) &&
       (!options.registry.selector.empty() ||
        options.positional.size() != 1))) {
    throw cp::Error("PKG0001",
                    "add requires <PKG>[@<VER>] [--registry R], or ALIAS "
                    "--path DIRECTORY | "
                    "--git URL [--rev H | --tag T | --branch B | --version V] "
                    "[--subdir D | "
                    "--package P]");
  }
  fs::path logical_root;
  const auto root = cp::Discover(options.manifest, &logical_root);
  if (options.path.empty() && !options.git.has_url) {
    if (options.positional.empty() || options.positional.size() > 2) {
      throw cp::Error("PKG0001", "add registry package takes PKG[@VER] [VER]");
    }
    std::string pkg_spec = options.positional[0];
    std::string req_ver =
        options.positional.size() == 2 ? options.positional[1] : std::string{};
    if (const auto at = pkg_spec.find('@'); at != std::string::npos) {
      if (!req_ver.empty() || at == 0 || at + 1 >= pkg_spec.size()) {
        throw cp::Error("PKG0001", "add takes PKG@VER, not both @VER and VER");
      }
      req_ver = pkg_spec.substr(at + 1);
      pkg_spec = pkg_spec.substr(0, at);
    }
    const std::string alias = cp::canonical_package_name(pkg_spec);
    cp::AddDependency(root, alias,
                      {fs::path(), "", "", "", "", req_ver, "", pkg_spec,
                       options.registry.selector, true},
                      report.locked, report.offline, logical_root);
  } else {
    cp::AddDependency(root, options.positional[0],
                      {options.path, options.git.url, options.git.rev,
                       options.git.tag, options.git.branch, options.git.version,
                       options.git.subdir, options.git.package, "", false},
                      report.locked, report.offline, logical_root);
  }
  report.graph =
      cp::Resolve(root, report.locked, true, report.offline, logical_root);
}

void RunUpdate(const ProjectOptions& options, ProjectReport& report) {
  // D-B19: a lock rewrite by definition, so --locked contradicts it.
  if (options.positional.size() > 1 || report.locked) {
    throw cp::Error("PKG0001",
                    "update takes at most one dependency alias and cannot "
                    "use --locked");
  }
  fs::path logical_root;
  const auto root = cp::Discover(options.manifest, &logical_root);
  report.graph = cp::Update(
      root, options.positional.empty() ? std::string() : options.positional[0],
      report.offline, logical_root);
  if (!report.quiet && report.json) {
    for (const auto& w : report.graph->warnings) {
      std::cerr << "warning: " << w << '\n';
    }
  }
}

}  // namespace

bool RunPackageCommand(const ProjectOptions& options, ProjectReport& report) {
  if (report.command == "new") {
    RunNew(options, report);
  } else if (report.command == "login") {
    RunLogin(options, report);
  } else if (report.command == "logout") {
    RunLogout(options, report);
  } else if (report.command == "publish") {
    RunPublish(options, report);
  } else if (report.command == "yank") {
    RunYank(options, report);
  } else if (report.command == "owner") {
    RunOwner(options, report);
  } else if (report.command == "upgrade") {
    RunUpgrade(options, report);
  } else if (report.command == "add") {
    RunAdd(options, report);
  } else if (report.command == "update") {
    RunUpdate(options, report);
  } else {
    return false;
  }
  report.Emit(0);
  return true;
}
}  // namespace crux::cli
