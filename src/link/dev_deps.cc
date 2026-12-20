#include "link/dev_deps.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

#include "base/digest.h"
#include "cache/products.h"
#include "hash.hpp"
#include "link/cache_files.h"
#include "link/dev_partition.h"
#include "link/dev_retention.h"
#include "link/flag_match.h"
#include "link/link_options.h"
#include "link/link_plan.h"
#include "link/std_bundle.h"
#include "link/windows_ctor.h"
#include "platform/file_stat.h"
#include "platform/files.h"
#include "platform/subprocess.h"

namespace crux {
namespace fs = std::filesystem;

std::optional<DevDepsResult> PrepareDevDeps(
    const Digest& secret, const DevDepsKeyInput& input,
    const std::vector<std::string>& export_symbols, const fs::path& runtime_obj,
    const fs::path& int128_archive,
    const std::vector<std::string>& system_link_args,
    const fs::path& cache_root, const fs::path& staging_dir,
    StatIndex* stat_index, bool windows_os, std::size_t link_threads,
    bool* spawned_linker) {
  if (spawned_linker) {
    *spawned_linker = false;
  }
  if (cache_root.empty() || !SharedLinkAvailable()) {
    return std::nullopt;
  }
  if (input.vendor_members.empty() &&
      input.std_members.size() < kStdBundleMinObjects) {
    return std::nullopt;
  }
  if (windows_os &&
      (export_symbols.empty() || export_symbols.size() > kDevDepsMaxExports)) {
    return std::nullopt;
  }

  try {
    RequireNoLinks(cache_root, fs::path("dev-deps"),
                   "dev-deps cache directory");
    const fs::path deps_dir = cache_root / "dev-deps";
    std::error_code ec;
    const auto dir_st = fs::symlink_status(deps_dir, ec);
    if (!ec && fs::exists(dir_st) && !fs::is_directory(dir_st)) {
      return std::nullopt;
    }
    if (ec || !fs::exists(dir_st)) {
      ec.clear();
      fs::create_directories(deps_dir, ec);
      if (ec) {
        return std::nullopt;
      }
    }
    RequireNoLinks(cache_root, fs::path("dev-deps"),
                   "dev-deps cache directory");

    const std::string key32 = to_hex(DevDepsKey(secret, input)).substr(0, 32);
    const std::string dll_name = windows_os ? ("dev-deps-" + key32 + ".dll")
                                            : ("libdevdeps-" + key32 + ".so");
    const std::string lib_name =
        windows_os ? ("dev-deps-" + key32 + ".lib") : std::string();
    const std::string meta_name = key32 + ".sha";

    RequireNoLinks(deps_dir, fs::path(dll_name), "dev-deps shared library");
    if (windows_os) {
      RequireNoLinks(deps_dir, fs::path(lib_name), "dev-deps import library");
    }
    RequireNoLinks(deps_dir, fs::path(meta_name), "dev-deps metadata file");

    const fs::path dll_path = deps_dir / dll_name;
    const fs::path lib_path = windows_os ? (deps_dir / lib_name) : dll_path;
    const fs::path meta_path = deps_dir / meta_name;

    auto verify_file = [&](const fs::path& path,
                           const FileDigest& expected) -> bool {
      if (!QueryFileStat(path)) {
        return false;
      }

      return MatchesCachedProduct(secret, stat_index, path, kDevDepsMaxBytes,
                                  expected);
    };
    auto verify_pair = [&](const DevDepsMeta& expected) -> bool {
      if (!verify_file(dll_path, expected.dll)) {
        return false;
      }
      if (windows_os) {
        if (expected.implib.size == 0 ||
            !verify_file(lib_path, expected.implib)) {
          return false;
        }
      }
      return true;
    };

    if (QueryFileStat(meta_path)) {
      const auto meta_read = ReadBounded(meta_path, kDevDepsMaxMetaBytes);
      if (meta_read.status == BoundedRead::kOk) {
        if (const auto expected = ParseDevDepsMeta(secret, meta_read.text);
            expected && verify_pair(*expected)) {
          std::error_code touch_ec;
          fs::last_write_time(meta_path, fs::file_time_type::clock::now(),
                              touch_ec);
          return DevDepsResult{dll_path, lib_path, expected->dll, true,
                               input.include_runtime};
        }
      }
    }

    // Cache miss: link into uniquely named temp files in `deps_dir` (putting
    // `suffix` BEFORE
    // `.lib` so lld-link's sibling `.exp` file is uniquely named per
    // process/invocation).
    const std::string suffix = link_internal::BundleUniqueSuffix();
    const fs::path staged_dll =
        deps_dir / ("." + key32 + "-" + suffix + (windows_os ? ".dll" : ".so"));
    const fs::path staged_lib =
        windows_os ? (deps_dir / ("." + key32 + "-" + suffix + ".lib"))
                   : fs::path();
    const fs::path staged_exp =
        windows_os ? (deps_dir / ("." + key32 + "-" + suffix + ".exp"))
                   : fs::path();

    auto cleanup_staged = [&]() {
      std::error_code rm_ec;
      fs::remove(staged_dll, rm_ec);
      if (!staged_lib.empty()) {
        fs::remove(staged_lib, rm_ec);
      }
      if (!staged_exp.empty()) {
        fs::remove(staged_exp, rm_ec);
      }
    };

    std::vector<std::string> dll_inputs;
    dll_inputs.reserve(input.std_members.size() + input.vendor_members.size() +
                       8);
    for (const auto& m : input.std_members) {
      dll_inputs.push_back(m.path.string());
    }
    if (input.include_runtime && !runtime_obj.empty()) {
      dll_inputs.push_back(runtime_obj.string());
    }
    fs::path ctor_obj_path;
    if (windows_os && input.include_runtime && input.arch == "x86_64") {
      ctor_obj_path = staging_dir / ("dev-deps-mark-exe-" + suffix + ".obj");
      WriteWholeFile(ctor_obj_path,
                     link_internal::MakeWindowsMarkExecutableCtorObj());
      dll_inputs.push_back(ctor_obj_path.string());
    }
    if (!input.vendor_members.empty()) {
      if (!windows_os) {
        dll_inputs.emplace_back("--whole-archive");
      }
      for (const auto& v : input.vendor_members) {
        dll_inputs.push_back(v.path.string());
      }
      if (!windows_os) {
        dll_inputs.emplace_back("--no-whole-archive");
      }
    }
    if (!int128_archive.empty()) {
      dll_inputs.push_back(int128_archive.string());
    }

    std::vector<std::string> dll_extra;
    if (windows_os) {
      const fs::path def_path = staging_dir / ("dev-deps-" + suffix + ".def");
      std::string def_text = "LIBRARY \"" + dll_name + "\"\nEXPORTS\n";
      for (const auto& sym : export_symbols) {
        def_text += "  \"";
        def_text += sym;
        def_text += "\"\n";
      }
      WriteWholeFile(def_path, def_text);
      dll_extra.push_back("/DEF:" + def_path.string());
      dll_extra.push_back("/IMPLIB:" + staged_lib.string());
      if (!ctor_obj_path.empty()) {
        dll_extra.emplace_back("/INCLUDE:crux_dev_deps_mark_exe_ctor");
      }
    } else {
      dll_extra.push_back("-soname=" + dll_name);
      dll_extra.emplace_back("--no-undefined");
    }
    const auto tuned = ReleaseLinkArguments(0);
    dll_extra.insert(dll_extra.end(), tuned.begin(), tuned.end());
    const auto thread_args =
        LinkerThreadArguments(windows_os ? "windows" : "linux", link_threads);
    dll_extra.insert(dll_extra.end(), thread_args.begin(), thread_args.end());
    if (windows_os) {
      const auto crt_args = WindowsDevDepsDynamicCrtArgs();
      dll_extra.insert(dll_extra.end(), crt_args.begin(), crt_args.end());
    }
    dll_extra.insert(dll_extra.end(), system_link_args.begin(),
                     system_link_args.end());
    if (windows_os && !input.vendor_members.empty()) {
      // Exporting all code symbols of a vendored C archive (e.g. aws-lc socket
      // BIOs) can pull archive members that import standard Windows SDK
      // libraries beyond what the user's current call graph reached; import
      // libs add zero overhead when unreferenced.
      for (const char* sdk_lib :
           {"ws2_32.lib", "advapi32.lib", "bcrypt.lib", "crypt32.lib"}) {
        if (std::none_of(dll_extra.begin(), dll_extra.end(),
                         [&](const std::string& a) {
                           return link_internal::AsciiIContains(a, sdk_lib);
                         })) {
          dll_extra.emplace_back(sdk_lib);
        }
      }
    }

    const auto cmd = SharedLinkCommand(
        dll_inputs, staged_dll, staging_dir / ("dev-deps-" + suffix + ".rsp"),
        dll_extra);
    if (spawned_linker) {
      *spawned_linker = true;
    }
    const auto link_res = CaptureProcess(cmd, 1U << 20U, false, 0, nullptr,
                                         nullptr, nullptr, nullptr, true);
    if (link_res.exit_code != 0) {
      cleanup_staged();
      return std::nullopt;
    }
    const auto dll_digest =
        file_product_digest(secret, staged_dll, kDevDepsMaxBytes);
    if (!dll_digest || dll_digest->size == 0) {
      cleanup_staged();
      return std::nullopt;
    }
    FileDigest lib_digest{};
    if (windows_os) {
      const auto ld = file_product_digest(secret, staged_lib, kDevDepsMaxBytes);
      if (!ld || ld->size == 0) {
        cleanup_staged();
        return std::nullopt;
      }
      lib_digest = *ld;
      std::error_code rm_ec;
      fs::remove(staged_exp, rm_ec);
    }
    const DevDepsMeta meta{*dll_digest, lib_digest};
    if (!link_internal::PublishBundleBestEffort(staged_dll, dll_path)) {
      if (!verify_file(dll_path, meta.dll)) {
        cleanup_staged();
        return std::nullopt;
      }
    }
    if (windows_os) {
      if (!link_internal::PublishBundleBestEffort(staged_lib, lib_path)) {
        if (!verify_file(lib_path, meta.implib)) {
          cleanup_staged();
          return std::nullopt;
        }
      }
    }
    const fs::path staged_meta =
        deps_dir / ("." + key32 + ".sha.tmp-" + suffix);
    try {
      WriteWholeFile(staged_meta, FormatDevDepsMeta(secret, meta));
      (void)link_internal::PublishBundleBestEffort(staged_meta, meta_path);
    } catch (const std::exception&) {
      fs::remove(staged_meta, ec);
    }
    link_internal::TrimDevDepsCache(deps_dir, key32);
    return DevDepsResult{dll_path, lib_path, meta.dll, false,
                         input.include_runtime};
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

std::vector<std::string> WindowsDevDepsDynamicCrtArgs() {
  return {
      "/NODEFAULTLIB:libcmt",
      "/NODEFAULTLIB:libcmtd",
      "/NODEFAULTLIB:libvcruntime",
      "/NODEFAULTLIB:libvcruntimed",
      "/NODEFAULTLIB:libucrt",
      "/NODEFAULTLIB:libucrtd",
      "msvcrt.lib",
      "vcruntime.lib",
      "ucrt.lib",
  };
}

}  // namespace crux
