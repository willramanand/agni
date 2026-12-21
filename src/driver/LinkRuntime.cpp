#include "driver/LinkRuntime.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "cache/Products.hpp"
#include "cache/StatIndex.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "driver/BuildIdentity.hpp"
#include "driver/CacheState.hpp"
#include "driver/FilePlan.hpp"
#include "driver/FileRequest.hpp"
#include "driver/LinkDemands.hpp"
#include "driver/LinkStaging.hpp"
#include "platform/FileStat.hpp"
#include "platform/Files.hpp"
#include "platform/VendorCatalog.hpp"
#include "source/SourceFile.hpp"
#include "stage_timer.hpp"
#include "target.hpp"

namespace Agni {
namespace fs = std::filesystem;
namespace {
// The embedded runtime + builtins archive: reused content-addressed from
// `<cache_root>/embedded-runtime/` when persistent incremental caching is
// active (never `<cache_root>/runtime/`, verified via `require_no_links` +
// `stat_index` or streaming BLAKE3, atomic temp+publish on miss), falling back
// to private staging.

fs::path Materialize(const fs::path& root, StatIndex& stat_index,
                     bool use_persistent_link_cache,
                     const fs::path& staged_fallback,
                     const std::string& cached_name, std::string_view bytes,
                     const std::string& expected_fp, Source& source) {
  if (use_persistent_link_cache) {
    fs::path tmp;
    std::error_code ec;
    const auto fail_cache = [&]() {
      if (!tmp.empty()) {
        fs::remove(tmp, ec);
        tmp.clear();
      }
    };
    if (TryRequireNoLinks(root, fs::path("embedded-runtime"),
                          "embedded runtime cache directory")) {
      const fs::path rt_dir = root / "embedded-runtime";
      const auto dir_st = fs::symlink_status(rt_dir, ec);
      const bool not_dir =
          !ec && fs::exists(dir_st) && !fs::is_directory(dir_st);
      if (!not_dir) {
        if (ec || !fs::exists(dir_st)) {
          ec.clear();
          fs::create_directories(rt_dir, ec);
        }
        if (!ec &&
            TryRequireNoLinks(root, fs::path("embedded-runtime"),
                              "embedded runtime cache directory") &&
            TryRequireNoLinks(rt_dir, fs::path(cached_name),
                              "embedded runtime cache file")) {
          const fs::path cached = rt_dir / cached_name;
          auto verified = [&]() {
            if (!QueryFileStat(cached)) {
              return false;
            }
            const auto actual =
                stat_index.RawFingerprintOf(cached, bytes.size() + 1);
            return actual && *actual == expected_fp;
          };
          if (verified()) {
            return cached;
          }
          tmp = rt_dir / ("." + cached_name + ".tmp-" + UniqueStagingSuffix());
          if (TryWriteWholeFile(tmp, bytes)) {
            if (TryPublishFile(tmp, cached)) {
              return cached;
            }
            fail_cache();
            if (verified()) {
              return cached;
            }
          } else {
            fail_cache();
          }
        }
      }
    }
  }
  if (auto wr = TryWriteWholeFile(staged_fallback, bytes); !wr) {
    RecordFailure(source,
                  Diagnostic{"E9000", wr.error(), {0, 0},
                             source.Locate({0, 0})});
    return {};
  }
  return staged_fallback;
}
}  // namespace

LinkRuntime::LinkRuntime(const FileRequest& file_request,
                         const FilePlan& file_plan,
                         const BuildIdentity& build_identity,
                         CacheState& cache_state,
                         const ProgramLinkDemands& link_demands, Source& source,
                         const fs::path& staged_runtime,
                         const fs::path& staged_int128,
                         bool use_persistent_link_cache) {
  const auto& vendor_needed = link_demands.vendor_needed;
  StageScope runtime_stage("runtime_stage");
  linked_runtime =
      Materialize(file_request.cache_root, cache_state.stat_index,
                  use_persistent_link_cache, staged_runtime,
                  "rt-" + build_identity.runtime_fp + ".o",
                  file_plan.runtime_bytes, build_identity.runtime_fp, source);
  if (linked_runtime.empty()) {
    ok = false;
    return;
  }
  // Vendored C (history.md#vendored-c step 6 slice 2, D-C35): the used modules'
  // `links` closure, every library before its deps, each archive once, after
  // the objects that call them and before the 128-bit helpers. No vendored
  // module -> nothing added and no file access, so the line is byte-identical
  // to a build without vendored C.
  if (!vendor_needed.empty()) {
    const auto vendor_dir_res = TryVendorRoot();
    if (!vendor_dir_res) {
      RecordFailure(source,
                    Diagnostic{"E9000", vendor_dir_res.error(), {0, 0},
                               source.Locate({0, 0})});
      ok = false;
      return;
    }
    vendor_dir = *vendor_dir_res;
  } else {
    vendor_dir.clear();
  }
  vendored = VendorLinkInputs(vendor_needed, vendor_dir);
  if (!vendored.m_Error.empty()) {
    RecordFailure(source,
                  Diagnostic{"E9002", "cannot link vendored C: " + vendored.m_Error,
                             {0, 0}, source.Locate({0, 0})});
    ok = false;
    return;
  }
  // R1d step 2 (D531): the 128-bit helpers, after every object that may call
  // them (an archive resolves only earlier references) and before the
  // toolchain's own libraries, so ours win over libgcc / clang_rt.
  linked_int128 =
      Materialize(file_request.cache_root, cache_state.stat_index,
                  use_persistent_link_cache, staged_int128,
                  "builtins-" + build_identity.int128_fp + ".a",
                  file_plan.int128_bytes, build_identity.int128_fp, source);
  if (linked_int128.empty()) {
    ok = false;
    return;
  }
  runtime_stage.stop();

  // L5.1b: OS import libraries from reached `@link::library` externs plus any
  // OS system libraries required by linked vendored C static archives, once
  // each, unless
  // `--link-lib` already named them.
  auto add_system_link = [&](std::string_view system) {
    if (std::find(file_request.link_libraries.begin(),
                  file_request.link_libraries.end(),
                  system) == file_request.link_libraries.end() &&
        std::find(system_links.begin(), system_links.end(), system) ==
            system_links.end()) {
      system_links.emplace_back(system);
      system_link_args.push_back(
          link_library_argument(*file_plan.selected, system));
    }
  };
  for (const auto& system : link_demands.system_links) {
    add_system_link(system);
  }
  for (const auto& vlib : vendored.m_Libs) {
    for (const auto system :
         VendorArchiveSystemLinks(vlib, file_plan.selected->os)) {
      add_system_link(system);
    }
  }
}
}  // namespace Agni
