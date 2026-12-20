#ifndef AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_
#define AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::bind_c {

namespace fs = std::filesystem;

struct Options {
  fs::path header;
  std::string raw_header;
  std::string module;
  std::string target;
  std::vector<fs::path> includes;
  std::vector<std::string> defines;
  std::optional<fs::path> sysroot;
  // R6a.9d: trusted `-isystem` roots whose declarations are not bound (clang's
  // builtin headers, a C runtime / SDK's support headers).
  std::vector<fs::path> system_includes;
  // R6a.9e slice 3 (D795): add libclang's own builtin headers (stddef.h,
  // stdint.h) as the last system root, found beside the configured libclang
  // without loading it.
  bool clang_builtins = false;
  fs::path out;
  // HX1.7 (L1604): `agni build` passes the package root (+ env-rooted include
  // dirs): the manifest checked its paths at parse; a link swapped in since
  // then resolves outside here.
  std::vector<fs::path> confine;
  // R6a.9e slice 3 (D794): wall-clock budget for the libclang work (parse +
  // collect).
  unsigned timeout_seconds = 600;
  // H9.3a (D-C74): annotation overlay TOML (hand-written or
  // scripts/vk_overlay.py output).
  std::optional<fs::path> overlay;
  std::string overlay_digest;  // set by generate(): part of the cache key
  // H9.3b (D-C71): bind CINTERFACE COM declarations as interfaces + wrappers
  // (Windows only).
  bool com = false;
  // H9.3d (D-C398): interfaces that also get an Agni implementation (`XImpl`,
  // `X.implement`); sorted + unique specs `X` or `X:Base1,Base2` (D-C399: the
  // bases QueryInterface also answers), a vector so Options stays
  // nothrow-constructible.
  std::vector<std::string> com_implement;
  // NC.1 (history.md#vortex-net-crypto): strip a vendored-C symbol prefix
  // (`crux_<lib>_<maj>_<min>_`) from bound Agni function names while keeping
  // `@link::name("<prefixed>")`.
  std::string strip_prefix;
  // CI.3 (D-CI3-1): also emit `pub reflect c struct <name>`, one extern
  // fn-pointer field per bound function, for std::dylib `load_table` /
  // `resolve_table` (empty = off).
  std::string dylib_table;
  // G0.3 Phase 1 options: `--cimport`, request-keyed `--cache-dir`,
  // `--pkg-config`, `${ENV}`, string `#define` -> `CStr`, and clang AST + `-E
  // -dM` fallback.
  bool cimport_mode = false;
  bool string_macros = false;
  bool dependency_mode = false;
  bool clang_fallback = false;
  bool force_clang_fallback = false;
  fs::path caller_dir;
  fs::path cache_dir;
  std::string clang_bin;
  std::string pkg_config_bin;
  std::vector<std::string> pkg_configs;
  std::vector<std::string> env_includes;
  std::vector<std::string> env_system_includes;
};

// CI.3 (D-CI3-1): bounds on the dylib table built from an (untrusted-ish)
// header.
inline constexpr size_t kDylibTableMaxFields = 65536;
inline constexpr size_t kDylibTableMaxSymbol = 1024;
inline constexpr size_t kDylibTableMaxName = 255;

bool AsciiCIdentifier(std::string_view name);
bool ReservedTypeName(const std::string& name);

// Joins the parts into one string with a single allocation (a `+` chain makes a
// temporary per operator: clang-tidy
// performance-inefficient-string-concatenation).
template <typename... Parts>
std::string Cat(const Parts&... parts) {
  std::string out;
  out.reserve((std::string_view(parts).size() + ... + 0));
  (out.append(std::string_view(parts)), ...);
  return out;
}

std::string AgniName(const std::string& c_name);
bool ModulePathOk(std::string_view path);
fs::path CanonicalOrEmpty(const fs::path& path);
bool Under(const fs::path& file, const fs::path& root);
[[nodiscard]] std::expected<Options, std::string> ParseOptions(int argc,
                                                               char** argv);
void Usage(std::ostream& out);

}  // namespace crux::bind_c

#endif  // AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_
