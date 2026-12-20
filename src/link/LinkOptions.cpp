#include "link/LinkOptions.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "link/FlagMatch.hpp"
#include "native_tools.hpp"
#include "platform/Environment.hpp"

namespace Agni {
namespace fs = std::filesystem;

namespace link_internal {
namespace {
char AsciiLower(char c) {
  const auto u = static_cast<unsigned char>(c);
  return (u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A'))
                                : static_cast<char>(u);
}
}  // namespace
bool AsciiIContains(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) {
    return true;
  }
  if (haystack.size() < needle.size()) {
    return false;
  }
  for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    bool match = true;
    for (std::size_t j = 0; j < needle.size(); ++j) {
      if (AsciiLower(haystack[i + j]) != AsciiLower(needle[j])) {
        match = false;
        break;
      }
    }
    if (match) {
      return true;
    }
  }
  return false;
}

bool AsciiIStartsWith(std::string_view text, std::string_view prefix) {
  if (text.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (AsciiLower(text[i]) != AsciiLower(prefix[i])) {
      return false;
    }
  }
  return true;
}
bool LinkIncrementalDisabledByEnv() {
  const auto value = TryAgniEnv("NO_INCREMENTAL");
  return value && *value && !(*value)->empty() && **value != "0";
}
}  // namespace link_internal
std::expected<std::vector<std::string>, std::string> SanitizerLinkArguments(
    std::string_view set) {
  static const char* const kAddress[] = {CRUX_LINK_ASAN_ARGUMENTS nullptr};
  static const char* const kFuzzer[] = {CRUX_LINK_FUZZER_ARGUMENTS nullptr};
  static const char* const kBoth[] = {CRUX_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
  static const char* const kThread[] = {CRUX_LINK_TSAN_ARGUMENTS nullptr};
  const char* const* captured = set == "address"          ? kAddress
                                : set == "fuzzer"         ? kFuzzer
                                : set == "address,fuzzer" ? kBoth
                                : set == "thread"         ? kThread
                                                          : nullptr;
  std::vector<std::string> arguments;
  for (const auto* const* at = captured; at && *at; ++at) {
    auto resolved = native_tools::sanitizer_argument(*at);
    if (!resolved) {
      return std::unexpected("missing compiler-rt for selected AGNI_CLANG");
    }
    arguments.push_back(std::move(*resolved));
  }
  // R8.2 slice 2 (D884): the sanitizer runtime archives carry SHT_LLVM_ADDRSIG
  // sections lld cannot use (sh_link 0), and `--icf=safe` warns once per such
  // section (~126 lines per link). Folding buys nothing in a sanitized build:
  // the later `--icf=none` wins.
  static const char* const kBase[] = {CRUX_LINK_ARGUMENTS nullptr};
  const bool safe_icf = std::any_of(
      std::begin(kBase), std::end(kBase) - 1,
      [](const char* a) { return std::string_view(a) == "--icf=safe"; });
  // Only when a runtime is actually linked: a set this toolchain did not
  // capture (empty list) links unsanitized, so the base `--icf=safe` stays.
  if (!arguments.empty() && safe_icf) {
    arguments.emplace_back("--icf=none");
  }
  return arguments;
}

std::vector<std::string> ReleaseLinkArguments(int opt_level) {
  if (opt_level > 1) {
    return {};
  }
  static const char* const kBase[] = {CRUX_LINK_ARGUMENTS nullptr};
#ifdef _WIN32
  auto ascii_iequals = [](std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
      return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
      const auto ca = static_cast<unsigned char>(a[i]);
      const auto cb = static_cast<unsigned char>(b[i]);
      const char la = (ca >= 'A' && ca <= 'Z')
                          ? static_cast<char>(ca + ('a' - 'A'))
                          : static_cast<char>(ca);
      const char lb = (cb >= 'A' && cb <= 'Z')
                          ? static_cast<char>(cb + ('a' - 'A'))
                          : static_cast<char>(cb);
      if (la != lb) {
        return false;
      }
    }
    return true;
  };
  const bool has_icf =
      std::any_of(std::begin(kBase), std::end(kBase) - 1, [&](const char* a) {
        return ascii_iequals(a, "/OPT:ICF") || ascii_iequals(a, "-OPT:ICF");
      });
  if (has_icf) {
    return {"/OPT:NOICF"};
  }
#else
  const bool has_icf = std::any_of(
      std::begin(kBase), std::end(kBase) - 1,
      [](const char* a) { return std::string_view(a) == "--icf=safe"; });
  if (has_icf) {
    return {"--icf=none"};
  }
#endif
  return {};
}

std::vector<std::string> DeadStripLinkArguments(std::string_view os,
                                                bool debug_enabled) {
  static const char* const kBase[] = {CRUX_LINK_ARGUMENTS nullptr};
  if (os == "windows") {
    auto ascii_iequals = [](std::string_view a, std::string_view b) {
      if (a.size() != b.size()) {
        return false;
      }
      for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const char la = (ca >= 'A' && ca <= 'Z')
                            ? static_cast<char>(ca + ('a' - 'A'))
                            : static_cast<char>(ca);
        const char lb = (cb >= 'A' && cb <= 'Z')
                            ? static_cast<char>(cb + ('a' - 'A'))
                            : static_cast<char>(cb);
        if (la != lb) {
          return false;
        }
      }
      return true;
    };
    const bool has_opt_ref =
        std::any_of(std::begin(kBase), std::end(kBase) - 1, [&](const char* a) {
          return ascii_iequals(a, "/OPT:REF") || ascii_iequals(a, "-OPT:REF");
        });
    if (debug_enabled || !has_opt_ref) {
      return {"/OPT:REF"};
    }
  } else if (os == "linux") {
    const bool has_gc = std::any_of(
        std::begin(kBase), std::end(kBase) - 1,
        [](const char* a) { return std::string_view(a) == "--gc-sections"; });
    if (!has_gc) {
      return {"--gc-sections"};
    }
  }
  return {};
}

std::vector<std::string> LinkerThreadArguments(std::string_view os,
                                               std::size_t threads) {
  if (threads == 0) {
    return {};
  }
  const std::string linker_name = native_tools::linker().filename().string();
  if (!link_internal::AsciiIContains(linker_name, "lld")) {
    return {};
  }
  if (os == "windows") {
    return {"/threads:" + std::to_string(threads)};
  }
  if (os == "linux") {
    return {"--threads=" + std::to_string(threads)};
  }
  return {};
}

std::vector<std::string> ThinLtoCacheArguments(std::string_view os,
                                               const fs::path& cache_dir,
                                               bool incremental) {
  if (!incremental || cache_dir.empty() ||
      link_internal::LinkIncrementalDisabledByEnv()) {
    return {};
  }
  const std::string linker_name = native_tools::linker().filename().string();
  if (!link_internal::AsciiIContains(linker_name, "lld")) {
    return {};
  }
  if (os == "windows") {
    return {"/lldltocache:" + cache_dir.string()};
  }
  if (os == "macos" || os == "darwin") {
    return {"-cache_path_lto", cache_dir.string()};
  }
  return {"--thinlto-cache-dir=" + cache_dir.string()};
}

fs::path AsanRuntimeDll() { return native_tools::runtime_file(CRUX_ASAN_DLL); }

}  // namespace Agni
