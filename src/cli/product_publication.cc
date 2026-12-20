#include "cli/product_publication.h"

#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "cache/key_file.h"
#include "cache/object_store.h"
#include "integrations/veyl/project_build.h"
#include "noop.hpp"
#include "package/error.h"
#include "package/package_graph.h"
#include "platform/files.h"
#include "progress.hpp"
#include "support/tool_name.h"

namespace crux::cli {
namespace fs = std::filesystem;

void ProductPublication::GuardMetadata(const fs::path& written,
                                       const char* what) const {
  for (const auto& [id, package] : graph.packages) {
    (void)id;
    if (crux::SamePath(written, package.root / "agni.toml") ||
        crux::SamePath(written, package.root / "agni.lock") ||
        crux::SamePath(written, package.root / "crux.toml") ||
        crux::SamePath(written, package.root / "crux.lock")) {
      throw project::Error(
          "PKG0003", std::string(what) +
                         " must not overwrite package metadata or a linked "
                         "alias of it");
    }
  }
}

void ProductPublication::Preflight(const fs::path& destination) const {
  if (integration) {
    if (!copy_to.empty()) {
      const auto inside_copy = copy_to.lexically_relative(root);
      if (!inside_copy.empty() && (*inside_copy.begin() == ".agni" ||
                                   *inside_copy.begin() == ".crux")) {
        crux::RequireNoLinks(root, inside_copy, "copy_to directory");
      }
      GuardMetadata(copy_to / destination.filename(), "copy output");
      if (fs::exists(copy_to) && !fs::is_directory(copy_to)) {
        throw project::Error(
            "PKG0002", "cannot create copy_to directory: " + copy_to.string());
      }
    }
    integration->Preflight(destination, copy_to);
  }
}

void ProductPublication::Publish(const fs::path& destination,
                                 const std::string& header,
                                 const RuntimeSidecar& runtime,
                                 std::vector<std::string>& copied) const {
  if (copy_to.empty()) {
    if (integration) {
      integration->Deploy(destination, copy_to, copied);
    }
    return;
  }
  const auto inside_copy = copy_to.lexically_relative(root);
  if (!inside_copy.empty() &&
      (*inside_copy.begin() == ".agni" || *inside_copy.begin() == ".crux")) {
    crux::RequireNoLinks(root, inside_copy, "copy_to directory");
  }
  std::error_code dir_ec;
  fs::create_directories(copy_to, dir_ec);
  if (dir_ec || !fs::is_directory(copy_to, dir_ec)) {
    throw project::Error(
        "PKG0002", "cannot create copy_to directory: " + copy_to.string());
  }
  const auto copy_artifact = [&](const fs::path& src, const char* what) {
    std::error_code src_ec;
    if (src.empty() || !fs::is_regular_file(src, src_ec) || src_ec) {
      return;
    }
    const fs::path dst_file = (copy_to / src.filename()).lexically_normal();
    if (crux::SamePath(src, dst_file)) {
      return;
    }
    GuardMetadata(dst_file, what);
    const fs::path staged =
        copy_to / ("." + dst_file.filename().string() + (".agni-copy.tmp"));
    std::error_code copy_ec;
    fs::copy_file(src, staged, fs::copy_options::overwrite_existing, copy_ec);
    if (copy_ec) {
      std::error_code ignored;
      fs::remove(staged, ignored);
      throw project::Error("PKG0002", "cannot copy " + src.string() + " to " +
                                          dst_file.string() + ": " +
                                          copy_ec.message());
    }
    crux::PublishFile(staged, dst_file);
    copied.push_back(dst_file.string());
    if (verbose) {
      const std::lock_guard<std::mutex> lock(verbose_mu);
      const crux::progress::Hold quiet_progress;
      std::cerr << '[' << crux::tool_name << "] copied " << dst_file.string()
                << '\n';
    }
  };
  copied.clear();
  // Validate and stage any dev-shared-deps runtime BEFORE publishing
  // `destination` so a failed check never leaves an orphan EXE without its DLL,
  // and verify the digest on the staged temp file to close any check-then-use
  // TOCTOU window.
  struct StagedDevDepsCopy {
    fs::path staged;
    fs::path dst_file;
  };
  std::optional<StagedDevDepsCopy> staged_dev_deps;
  if (runtime.effective_dev_shared_deps) {
    const fs::path slot = crux::cache_slot(
        fs::absolute(runtime.source).lexically_normal().string(),
        fs::absolute(destination).lexically_normal(),
        crux::opt_option(runtime.opt), false, runtime.sanitize_key,
        runtime.effective_lto);
    const fs::path slot_dir = runtime.cache_root / slot;
    crux::RequireNoLinks(slot_dir, fs::path("dev-deps-sidecar"),
                         "dev-deps sidecar");
    const auto sc = crux::ReadBounded(slot_dir / "dev-deps-sidecar", 512);
    if (sc.status != crux::BoundedRead::kOk) {
      throw project::Error(
          "PKG0002",
          "cannot copy dev-shared-deps runtime: missing or unreadable "
          "dev-deps-sidecar");
    }
    const auto secret_res = crux::LoadOrCreateCacheSecret();
    if (!secret_res) {
      throw std::runtime_error(secret_res.error());
    }
    const auto secret = *secret_res;
    const auto parsed = crux::parse_dev_deps_sidecar(secret, sc.text);
    if (!parsed) {
      throw project::Error(
          "PKG0002",
          "cannot copy dev-shared-deps runtime: invalid or tampered "
          "dev-deps-sidecar");
    }
    if (parsed->has_runtime) {
      const fs::path rt_src = destination.parent_path() / parsed->filename;
      crux::RequireNoLinks(destination.parent_path(),
                           fs::path(parsed->filename),
                           "dev-shared-deps runtime");
      std::error_code src_ec;
      if (!fs::is_regular_file(rt_src, src_ec) || src_ec) {
        throw project::Error(
            "PKG0002",
            "cannot copy dev-shared-deps runtime: missing adjacent runtime "
            "library '" +
                parsed->filename + "'");
      }
      const fs::path rt_dst = (copy_to / rt_src.filename()).lexically_normal();
      if (!crux::SamePath(rt_src, rt_dst)) {
        GuardMetadata(rt_dst, "copy dev-shared-deps runtime");
        const fs::path rt_staged =
            copy_to / ("." + rt_dst.filename().string() + (".agni-copy.tmp"));
        std::error_code copy_ec;
        fs::copy_file(rt_src, rt_staged, fs::copy_options::overwrite_existing,
                      copy_ec);
        if (copy_ec) {
          std::error_code ignored;
          fs::remove(rt_staged, ignored);
          throw project::Error("PKG0002", "cannot copy " + rt_src.string() +
                                              " to " + rt_dst.string() + ": " +
                                              copy_ec.message());
        }
        if (!crux::MatchesDevRuntime(secret, rt_staged, parsed->digest)) {
          std::error_code ignored;
          fs::remove(rt_staged, ignored);
          throw project::Error(
              "PKG0002",
              "cannot copy dev-shared-deps runtime: adjacent runtime "
              "library '" +
                  parsed->filename + "' failed integrity verification");
        }
        staged_dev_deps = StagedDevDepsCopy{rt_staged, rt_dst};
      } else {
        if (!crux::MatchesDevRuntime(secret, rt_src, parsed->digest)) {
          throw project::Error(
              "PKG0002",
              "cannot copy dev-shared-deps runtime: adjacent runtime "
              "library '" +
                  parsed->filename + "' failed integrity verification");
        }
      }
    }
  }
  try {
    if (integration) {
      integration->Deploy(destination, copy_to, copied);
    }
    copy_artifact(destination, "copy output");
    if (!header.empty()) {
      copy_artifact(fs::path(header), "copy C header");
    }
    const auto ext = destination.extension();
    if (ext == ".dll") {
      auto implib = destination;
      implib.replace_extension(".lib");
      copy_artifact(implib, "copy import library");
    }
    if (ext == ".exe" || ext == ".dll") {
      auto pdb = destination;
      pdb.replace_extension(".pdb");
      copy_artifact(pdb, "copy PDB");
    }
    if (staged_dev_deps) {
      crux::PublishFile(staged_dev_deps->staged, staged_dev_deps->dst_file);
      copied.push_back(staged_dev_deps->dst_file.string());
      if (verbose) {
        const std::lock_guard<std::mutex> lock(verbose_mu);
        const crux::progress::Hold quiet_progress;
        std::cerr << '[' << crux::tool_name << "] copied "
                  << staged_dev_deps->dst_file.string() << '\n';
      }
    }
  } catch (...) {
    if (staged_dev_deps) {
      std::error_code ignored;
      fs::remove(staged_dev_deps->staged, ignored);
    }
    throw;
  }
}
}  // namespace crux::cli
