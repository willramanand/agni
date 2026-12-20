#include "link/link_plan.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "config.hpp"
#include "link/flag_match.h"
#include "link/link_options.h"
#include "link/response_file.h"
#include "native_tools.hpp"
#ifdef _WIN32
#include "platform/environment.h"
#endif

namespace crux {
namespace fs = std::filesystem;

namespace {
bool IsThinLtoCacheFlag(std::string_view arg) {
  return link_internal::AsciiIStartsWith(arg, "/lldltocache:") ||
         link_internal::AsciiIStartsWith(arg, "-lldltocache:") ||
         arg.starts_with("--thinlto-cache-dir=") || arg == "-cache_path_lto";
}

bool IsLtoActiveFlag(std::string_view arg) {
  return link_internal::AsciiIStartsWith(arg, "/opt:lldlto") ||
         link_internal::AsciiIStartsWith(arg, "-opt:lldlto") ||
         arg.starts_with("--lto-O") || arg.starts_with("--lto=") ||
         arg == "-flto";
}

bool ObjectIsLlvmBitcode(const std::string& path) {
  std::ifstream in(fs::path(path), std::ios::binary);
  if (!in) {
    return false;
  }
  unsigned char hdr[4] = {};
  in.read(reinterpret_cast<char*>(hdr), 4);
  if (in.gcount() != 4) {
    return false;
  }
  // Raw LLVM bitcode ('B', 'C', 0xC0, 0xDE) or Darwin/wrapper bitcode (0xDE,
  // 0xC0, 0x17, 0x0B).
  return (hdr[0] == 'B' && hdr[1] == 'C' && hdr[2] == 0xC0 && hdr[3] == 0xDE) ||
         (hdr[0] == 0xDE && hdr[1] == 0xC0 && hdr[2] == 0x17 && hdr[3] == 0x0B);
}

std::string_view HostLinkOs() {
#if defined(_WIN32)
  return "windows";
#elif defined(__APPLE__)
  return "macos";
#else
  return "linux";
#endif
}
}  // namespace

namespace {
std::vector<std::string> ExpandLinkLine(const char* const* captured,
                                        bool shared,
                                        const std::vector<std::string>& objects,
                                        const fs::path& output,
                                        const fs::path& response_file,
                                        const std::vector<std::string>& extra);
}  // namespace

std::vector<std::string> LinkCommand(const std::vector<std::string>& objects,
                                     const fs::path& output,
                                     const fs::path& response_file,
                                     const std::vector<std::string>& extra) {
  static const char* const kCaptured[] = {CRUX_LINK_ARGUMENTS nullptr};
  return ExpandLinkLine(kCaptured, false, objects, output, response_file,
                        extra);
}

bool SharedLinkAvailable() {
  static const char* const kCaptured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
  return kCaptured[0] != nullptr;
}

std::vector<std::string> SharedLinkCommand(
    const std::vector<std::string>& objects, const fs::path& output,
    const fs::path& response_file, const std::vector<std::string>& extra) {
  static const char* const kCaptured[] = {CRUX_LINK_SHARED_ARGUMENTS nullptr};
  return ExpandLinkLine(kCaptured, true, objects, output, response_file, extra);
}

bool ArchiveAvailable() { return !native_tools::archiver().empty(); }

std::vector<std::string> ArchiveCommand(const std::vector<std::string>& members,
                                        const fs::path& output,
                                        const fs::path& response_file) {
  const auto archiver = native_tools::archiver();
  if (archiver.empty()) {
    throw std::runtime_error("missing native archiver (lld-link / llvm-ar)");
  }
  std::vector<std::string> arguments{archiver.string()};
#ifdef _WIN32
  // lld-link's llvm-lib mode (deterministic, no timestamps): archive inputs are
  // flattened into the output's members.
  arguments.insert(arguments.end(),
                   {"/lib", "/nologo", "/out:" + output.string()});
#else
  // q + L: append the members, an archive input's members flattened; D: no
  // timestamps / ids.
  arguments.insert(arguments.end(), {"qcsDL", output.string()});
#endif
  arguments.insert(arguments.end(), members.begin(), members.end());
  return WithResponseFile(std::move(arguments), response_file);
}

namespace {
std::vector<std::string> ExpandLinkLine(const char* const* captured,
                                        bool shared,
                                        const std::vector<std::string>& objects,
                                        const fs::path& output,
                                        const fs::path& response_file,
                                        const std::vector<std::string>& extra) {
  const std::string_view input = CRUX_LINK_INPUT_PLACEHOLDER,
                         placeholder = CRUX_LINK_OUTPUT_PLACEHOLDER;
  const auto linker = native_tools::linker();
  if (linker.empty()) {
    throw std::runtime_error(
        "missing linker (set AGNI_LLD to an absolute path)");
  }
  const bool portable = !native_tools::use_captured_sdk();
  std::vector<std::string> arguments{linker.string()};
#ifdef __linux__
  if (portable) {
    // The builder's captured ELF line contains its CRT objects, dynamic loader,
    // GCC versions and search paths. Let the host driver supply those instead.
    // Keep low-level arguments in order, including --whole-archive boundaries.
    arguments.insert(arguments.end(), objects.begin(), objects.end());
    arguments.emplace_back("--gc-sections");
  }
#else
  (void)shared;
#endif
  for (const auto* const* at = captured; *at; ++at) {
    const std::string_view argument = *at;
#ifdef __linux__
    if (portable) {
      if (argument == "--icf=safe") {
        arguments.emplace_back(argument);
      }
      continue;
    }
#elif defined(_WIN32)
    if (portable && (link_internal::AsciiIStartsWith(argument, "-libpath:") ||
                     link_internal::AsciiIStartsWith(argument, "/libpath:"))) {
      continue;
    }
#endif
    if (argument == input) {
      arguments.insert(arguments.end(), objects.begin(), objects.end());
    } else if (!placeholder.empty() && argument.ends_with(placeholder)) {
      arguments.push_back(std::string(argument.substr(
                              0, argument.size() - placeholder.size())) +
                          output.string());
    } else {
      arguments.emplace_back(argument);
    }
  }
#ifdef _WIN32
  if (portable) {
    // LIB directories are trusted only when absolute. Ignore the ambient
    // search list after passing those directories individually to lld-link.
    // With no complete SDK leave its normal VS/Windows discovery enabled.
    arguments.emplace_back("/lldignoreenv");
    const auto libs = EnvironmentValue("LIB").value_or("");
    std::string_view remaining(libs);
    bool crt = false, ucrt = false, sdk = false;
    while (!remaining.empty()) {
      const auto next = remaining.find(';');
      const fs::path dir(remaining.substr(0, next));
      std::error_code ec;
      if (dir.is_absolute() && fs::is_directory(dir, ec)) {
        const auto path = fs::canonical(dir, ec);
        if (!ec) {
          arguments.push_back("/libpath:" + path.string());
          crt |= fs::is_regular_file(path / "libcmt.lib", ec);
          ucrt |= fs::is_regular_file(path / "libucrt.lib", ec);
          sdk |= fs::is_regular_file(path / "kernel32.lib", ec);
        }
      }
      if (next == std::string_view::npos) {
        break;
      }
      remaining.remove_prefix(next + 1);
    }
    if (!(crt && ucrt && sdk)) {
      for (const auto& path : native_tools::installed_windows_sdk().libraries) {
        arguments.push_back("/libpath:" + path.string());
      }
    }
    if (crt && ucrt && sdk &&
        std::none_of(extra.begin(), extra.end(), [](const auto& arg) {
          return link_internal::AsciiIStartsWith(arg, "/winsysroot:") ||
                 link_internal::AsciiIStartsWith(arg, "-winsysroot:");
        })) {
      arguments.emplace_back("/winsysroot:NUL");
    }
    const auto root = native_tools::resource_root();
    if (!root.empty()) {
      for (const auto* subdir : {"x86_64-pc-windows-msvc", "windows"}) {
        std::error_code ec;
        if (fs::is_directory(root / subdir, ec)) {
          arguments.push_back("/libpath:" + (root / subdir).string());
        }
      }
    }
  }
  // Phase 4B: lld-link's `addLibSearchPaths()` probes Visual Studio via
  // COM/Registry (~10-15 ms per link) whenever `/winsysroot:` is absent, even
  // though link_command.cmake already captured every explicit MSVC/SDK
  // `-libpath:` from CRUX_HOST_LIB. Pass `/lldignoreenv` and
  // `/winsysroot:NUL` (the reserved Windows device name, never a directory)
  // ONLY when configure captured non-empty host MSVC/SDK libpaths
  // (CRUX_HAS_HOST_LIB) and the captured line carries a `-libpath:` outside
  // Clang's own resource dir.
#if CRUX_HAS_HOST_LIB
  const std::string linker_name = native_tools::linker().filename().string();
  if (!portable && link_internal::AsciiIContains(linker_name, "lld")) {
    bool has_host_libpath = false;
    bool has_ignoreenv = false;
    bool has_winsysroot = false;
    auto scan_overrides = [&](std::string_view a) {
      if (link_internal::AsciiIStartsWith(a, "-lldignoreenv") ||
          link_internal::AsciiIStartsWith(a, "/lldignoreenv")) {
        has_ignoreenv = true;
      }
      if (link_internal::AsciiIStartsWith(a, "-winsysroot:") ||
          link_internal::AsciiIStartsWith(a, "/winsysroot:")) {
        has_winsysroot = true;
      }
    };
    for (const auto& a : arguments) {
      if (link_internal::AsciiIStartsWith(a, "-libpath:") ||
          link_internal::AsciiIStartsWith(a, "/libpath:")) {
        const std::string_view dir = std::string_view(a).substr(9);
        if (!link_internal::AsciiIContains(dir, "\\lib\\clang\\") &&
            !link_internal::AsciiIContains(dir, "/lib/clang/")) {
          has_host_libpath = true;
        }
      }
      scan_overrides(a);
    }
    for (const auto& a : extra) {
      scan_overrides(a);
    }
    if (has_host_libpath) {
      if (!has_ignoreenv) {
        arguments.emplace_back("/lldignoreenv");
      }
      if (!has_winsysroot) {
        arguments.emplace_back("/winsysroot:NUL");
      }
    }
  }
#endif
#else
  // H1.6 (D86): panic traces print the ELF NT_GNU_BUILD_ID; ask lld for one
  // unless the captured driver line already does.
  if (std::none_of(
          arguments.begin(), arguments.end(),
          [](const std::string& a) { return a.starts_with("--build-id"); })) {
    arguments.emplace_back("--build-id=sha1");
  }
#endif
  const bool no_inc_env = link_internal::LinkIncrementalDisabledByEnv();
  bool has_thinlto_cache = false;
  bool lto_active = false;
  for (std::size_t i = 0; i < extra.size(); ++i) {
    const std::string& arg = extra[i];
    if (IsLtoActiveFlag(arg)) {
      lto_active = true;
    }
    if (IsThinLtoCacheFlag(arg)) {
      if (no_inc_env) {
        if (arg == "-cache_path_lto" && i + 1 < extra.size()) {
          ++i;
        }
        continue;
      }
      has_thinlto_cache = true;
      if (arg == "-cache_path_lto" && i + 1 < extra.size()) {
        arguments.push_back(arg);
        arguments.push_back(extra[++i]);
        continue;
      }
    }
    arguments.push_back(arg);
  }
  if (!no_inc_env && !has_thinlto_cache && !response_file.empty()) {
    if (!lto_active) {
      for (const auto& obj : objects) {
        if (ObjectIsLlvmBitcode(obj)) {
          lto_active = true;
          break;
        }
      }
    }
    if (lto_active) {
      const fs::path stage_dir = response_file.parent_path();
      const fs::path cache_slot = stage_dir.filename() == "staging"
                                      ? stage_dir.parent_path()
                                      : stage_dir;
      if (!cache_slot.empty()) {
        const fs::path lto_cache_dir = cache_slot / "thinlto-cache";
        std::error_code ec;
        fs::create_directories(lto_cache_dir, ec);
        const auto cache_args =
            ThinLtoCacheArguments(HostLinkOs(), lto_cache_dir, true);
        arguments.insert(arguments.end(), cache_args.begin(), cache_args.end());
      }
    }
  }
#ifdef __linux__
  if (portable) {
    const auto clang = native_tools::clang();
    if (clang.empty()) {
      throw std::runtime_error(
          "missing driver (set AGNI_CLANG to an absolute path)");
    }
    std::vector<std::string> driver{clang.string(),
                                    "--no-default-config",
                                    "--target=x86_64-unknown-linux-gnu",
                                    "-fuse-ld=lld",
                                    "--ld-path=" + linker.string(),
                                    "-o",
                                    output.string()};
    if (shared) {
      driver.emplace_back("-shared");
    }
    // Pass linker flags verbatim. In particular, -Wl, would split embedded
    // commas.
    for (std::size_t i = 1; i < arguments.size(); ++i) {
      auto& arg = arguments[i];
      if (i > objects.size() || arg.starts_with('-') ||
          !(arg.ends_with(".o") || arg.ends_with(".a") ||
            arg.ends_with(".bc"))) {
        driver.emplace_back("-Xlinker");
      }
      driver.push_back(std::move(arg));
    }
    return WithResponseFile(std::move(driver), response_file);
  }
#endif
  return WithResponseFile(std::move(arguments), response_file);
}
}  // namespace

}  // namespace crux
